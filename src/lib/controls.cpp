#include <lib/controls.h>
#include <platform/config.h>
#include <lib/window.h>
#include <platform/log.h>
#include <platform/time.h>
#include <SDL.h>
#include <platform/gxm.h>
#include <atomic>
#include <cstdlib>
#include <pthread.h>
#include <unistd.h>
#include <cmath>
#include <cstring>
#include <iterator>

namespace win32 { namespace controls
{

// The Vita pad is presented as the EMS USB2 PlayStation 2 adapter (VID 0B43, PID 0003): the game has a built-in
// binding table for that product, so no binding file is needed. On Linux the handheld's pad is presented the same
// way, its buttons read by position as the Vita's (readPad).
const char* const JoystickName       = "Gamepad";
const x86::reg32  JoystickDeviceType = 0x0204;      // DIDEVTYPE_JOYSTICK, DIDEVTYPEJOYSTICK_GAMEPAD
const GUID        JoystickProduct    = { 0x00030B43, 0x0000, 0x0000, { 0, 0, 'P', 'I', 'D', 'V', 'I', 'D' } };

// ---- Layout ----

// Joystick buttons by DirectInput index, in the adapter's PlayStation order. src/nfsu/main.cpp sets the default race
// actions and the menu actions of these indices. The game's original EMS table: 0 camera / back, 1 look back,
// 2 throttle / select, 3 brake / customise, 4 / 5 shift down / up, 6 nitrous, 7 handbrake, 9 pause,
// 12-15 steer and menu up, right, down, left. Select is a tap (button 8, respot): see the Mapper.
struct ButtonMapping
{
    Input input;
    int   button;
};

static const ButtonMapping s_buttons[] =
{
    { Triangle,  0 },
    { Circle,    1 },
    { Cross,     2 },
    { Square,    3 },
    { RearLeft,  4 },
    { RearRight, 5 },
    { L,         6 },
    { R,         7 },
    { Start,     9 },
    { DpadUp,    12 },
    { DpadRight, 13 },
    { DpadDown,  14 },
    { DpadLeft,  15 },
};

// Button that a short press of Select (no chord) reports: respot.
static const int s_selectTapButton = 8;
static const int s_buttonCount = 16;

// Keys held while an input is held: the d-pad moves the cursor of a text field (WM_KEYDOWN Left / Right).
struct KeyMapping
{
    Input    input;
    uint32_t keys;
};

static constexpr uint32_t keys(Key key) { return uint32_t(1) << key; }

static const KeyMapping s_keys[] =
{
    { DpadLeft,  keys(KeyLeft)   },
    { DpadRight, keys(KeyRight)  },
};

// Select + input. An input pressed while Select is held uses this table until it is released.
struct Chord
{
    Input    input;
    uint32_t keys;
    int      button;    // -1 for none
    bool     ime;       // opens the on-screen keyboard
};

static const Chord s_chords[] =
{
    { Triangle,  0, -1, true  },    // text entry
    // Handled in readPad (Linux); listed so they neither reach the game nor count as a Select tap.
    { Start,     0, -1, false },    // held a second: quit
    { R,         0, -1, false },    // swap the d-pad and the left stick
    { L,         0, -1, false },    // performance overlay
};

// How long a Select tap holds its button, enough for one game frame at 10 fps.
static const uint64_t s_tapUs = 100000;

// Left and right stick: dead zone and saturation as fractions of full deflection, and the response curve
// y = linear * x + (1 - linear) * x^3 between them (finer aim near the centre).
static const float s_stickDeadZone   = 0.08f;
static const float s_stickSaturation = 0.94f;
static const float s_stickLinear     = 0.6f;

// Right stick deflection at which hat 1 reports a direction.
static const float s_rightHatThreshold = 0.5f;


// ---- Keys ----

// Order of enum Key.
static const KeyCode s_keyCodes[] =
{
    { 0x26, 0x48, true  },  // up
    { 0x28, 0x50, true  },  // down
    { 0x25, 0x4B, true  },  // left
    { 0x27, 0x4D, true  },  // right
    { 0x1B, 0x01, false },  // escape
    { 0x0D, 0x1C, false },  // enter
    { 0x10, 0x2A, false },  // left shift
    { 0x2E, 0x53, true  },  // delete
    { 0x70, 0x3B, false },  // F1
    { 0x71, 0x3C, false },  // F2
    { 0x72, 0x3D, false },  // F3
};
static_assert(std::size(s_keyCodes) == KeyCount, "s_keyCodes must list every Key");
static_assert(KeyCount <= 32, "keys are a 32-bit set");
static_assert(InputCount <= 32, "inputs are a 32-bit set");

// Set-1 scancodes of A..Z and 0..9.
static const x86::reg8 s_letterScancodes[26] =
{
    0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
    0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C,
};
static const x86::reg8 s_digitScancodes[10] = { 0x0B, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A };

const KeyCode& keyCode(Key key)
{
    return s_keyCodes[key];
}

const KeyCode& shiftKey()
{
    return s_keyCodes[KeyLeftShift];
}

bool characterKey(char c, KeyCode* key, bool* shift)
{
    *shift = c >= 'A' && c <= 'Z';
    if (c >= 'a' && c <= 'z')
        *key = KeyCode{ x86::reg32('A' + (c - 'a')), s_letterScancodes[c - 'a'], false };
    else if (*shift)
        *key = KeyCode{ x86::reg32(c), s_letterScancodes[c - 'A'], false };
    else if (c >= '0' && c <= '9')
        *key = KeyCode{ x86::reg32(c), s_digitScancodes[c - '0'], false };
    else if (c == ' ')
        *key = KeyCode{ 0x20, 0x39, false };
    else
        return false;
    return true;
}

// ---- Joystick ----

uint32_t buttonMask(Input input)
{
    uint32_t mask = 0;
    for (const ButtonMapping& mapping : s_buttons)
    {
        if (mapping.input == input)
            mask |= uint32_t(1) << mapping.button;
    }
    return mask;
}

// The adapter's four axes: X, Y (left stick), Z (combined pedal, held centred) and Rz (right stick Y).
bool axisPresent(Axis axis)
{
    return axis == AxisX || axis == AxisY || axis == AxisZ || axis == AxisRz;
}

x86::reg32 presentAxisCount()
{
    return 4;
}

x86::reg32 joystickButtonCount()
{
    return s_buttonCount;
}

static const char* s_buttonNames[s_buttonCount] = {};
static const char* s_axisNames[AxisCount] = {};

void setObjectNames(const char* const* buttons, x86::reg32 buttonCount, const char* const* axes)
{
    for (x86::reg32 i = 0; i < x86::reg32(s_buttonCount); ++i)
        s_buttonNames[i] = buttons && i < buttonCount ? buttons[i] : nullptr;
    for (int i = 0; i < AxisCount; ++i)
        s_axisNames[i] = axes ? axes[i] : nullptr;
}

const char* buttonName(x86::reg32 button)
{
    return button < x86::reg32(s_buttonCount) ? s_buttonNames[button] : nullptr;
}

const char* axisName(Axis axis)
{
    return axis >= 0 && axis < AxisCount ? s_axisNames[axis] : nullptr;
}

// ---- Pad ----

// The handheld's pad through SDL's game controller API. Buttons by position, as on the Vita: SDL names them by an
// Xbox pad's places (A bottom, B right, X left, Y top), which are the PlayStation's Cross, Circle, Square and
// Triangle. L1 / R1 are the Vita's L / R, L2 / R2 the rear touch halves (shift down / up).
//
// Chords with Select (also in s_chords, so the game never sees them):
//   Select + Start held QuitHoldMs: the game is asked to close (WM_QUIT); if it is still running QuitGraceMs later
//                                   the process ends. PortMaster's gptokeyb hotkey kills it too.
//   Select + R1: the d-pad and the left stick swap (NFSU_DPAD_STICK=1 starts swapped).
//   Select + L1: the frame rate meter (shown or hidden; show_fps=on starts with it shown).
// NFSU_SWAP_AB=1 / NFSU_SWAP_XY=1 swap the bottom and right / left and top buttons, for a pad whose mapping comes
// out crossed. muOS's own pad maps its buttons by the letters printed on them: they are put back by position
// (NFSU_FACE_FIX=0 keeps muOS's mapping).

static const Uint32 QuitHoldMs = 1000;
static const Uint32 QuitGraceMs = 5000;
static const float  SwapOn = 0.5f;      // stick to d-pad: pressed past half tilt,
static const float  SwapOff = 0.3f;     // released under 30%
static const int    TriggerOn = 32767 / 3;

static SDL_GameController* s_pad = nullptr;
static bool   s_padInit = false;
static bool   s_swapAB = false, s_swapXY = false, s_faceFix = true;
static bool   s_swapped = false;
static Uint32 s_quitSince = 0;
static bool   s_quitting = false;
static bool   s_comboR = false, s_comboL = false;
static uint32_t s_stickDirs = 0;        // swapped: d-pad directions the left stick holds (hysteresis)

static bool envOn(const char* name, bool otherwise)
{
    const char* e = getenv(name);
    return e && *e ? e[0] == '1' : otherwise;
}

static void* quitBackstop(void*)
{
    usleep(QuitGraceMs * 1000);
    pf::logInfo("quit: the game did not close in %u ms, ending it", unsigned(QuitGraceMs));
    pf::logShutdown();
    _Exit(0);
}

static void requestQuit()
{
    pf::logInfo("quit: Select+Start held");
    s_quitting = true;
    Window::postQuit();
    pthread_t thread;
    if (pthread_create(&thread, nullptr, &quitBackstop, nullptr) == 0)
        pthread_detach(thread);
}

// muOS-Keys maps its face buttons by their letters (Nintendo's places): put them back by position.
static void faceFix()
{
    static const char kLabel[] = ",a:b2,b:b3,x:b4,y:b5,";
    static const char kPlace[] = ",a:b3,b:b2,x:b5,y:b4,";
    const char* name = SDL_GameControllerName(s_pad);
    if (!s_faceFix || !name || strcmp(name, "muOS-Keys") != 0)
        return;
    char* mapping = SDL_GameControllerMapping(s_pad);
    if (!mapping)
        return;
    if (char* at = strstr(mapping, kLabel))
    {
        memcpy(at, kPlace, sizeof(kPlace) - 1);
        if (SDL_GameControllerAddMapping(mapping) >= 0)
            pf::logInfo("input: muOS's pad maps its face buttons by their letters; by position here "
                        "(NFSU_FACE_FIX=0 to keep them)");
    }
    SDL_free(mapping);
}

static void openPad()
{
    if (!s_padInit)
    {
        s_padInit = true;
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER) && SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0)
            pf::logError("input: SDL game controllers: %s", SDL_GetError());
        s_swapAB = envOn("NFSU_SWAP_AB", false);
        s_swapXY = envOn("NFSU_SWAP_XY", false);
        s_faceFix = envOn("NFSU_FACE_FIX", true);
        s_swapped = envOn("NFSU_DPAD_STICK", false);
        if (s_swapped)
            pf::logInfo("input: d-pad and left stick swapped (NFSU_DPAD_STICK=1)");
    }
    if (s_pad && SDL_GameControllerGetAttached(s_pad))
        return;
    if (s_pad)
    {
        SDL_GameControllerClose(s_pad);
        s_pad = nullptr;
    }
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
    {
        if (!SDL_IsGameController(i))
            continue;
        s_pad = SDL_GameControllerOpen(i);
        if (s_pad)
        {
            pf::logInfo("input: pad \"%s\"", SDL_GameControllerName(s_pad));
            faceFix();
            break;
        }
    }
}

static float axisValue(SDL_GameControllerAxis axis)
{
    const float v = float(SDL_GameControllerGetAxis(s_pad, axis)) / 32767.0f;
    return v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
}

// NFSU_KEYBOARD=1: the keyboard as a pad (smoke tests on a PC, tools/smoke): arrows the d-pad, Return Start, X Cross,
// C Circle, Z Square, S Triangle, Escape Select, Q L1, W R1. Off by default: on the handhelds gptokeyb may turn the pad
// into keys, which would then count twice.
static uint32_t keyboardInputs()
{
    static const bool on = [] {
        const char* v = getenv("NFSU_KEYBOARD");
        return v && *v == '1';
    }();
    if (!on)
        return 0;
    SDL_PumpEvents();
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    const Uint8* keys = SDL_GetKeyboardState(nullptr);
    static const struct { SDL_Scancode key; Input input; } Map[] = {
        { SDL_SCANCODE_UP, DpadUp }, { SDL_SCANCODE_DOWN, DpadDown }, { SDL_SCANCODE_LEFT, DpadLeft },
        { SDL_SCANCODE_RIGHT, DpadRight }, { SDL_SCANCODE_RETURN, Start }, { SDL_SCANCODE_X, Cross },
        { SDL_SCANCODE_C, Circle }, { SDL_SCANCODE_Z, Square }, { SDL_SCANCODE_S, Triangle },
        { SDL_SCANCODE_ESCAPE, Select }, { SDL_SCANCODE_Q, L }, { SDL_SCANCODE_W, R },
    };
    uint32_t inputs = 0;
    for (const auto& m : Map)
        if (keys[m.key])
            inputs |= bit(m.input);
    static uint32_t s_logged = 0;
    if (inputs != s_logged)
    {
        pf::logInfo("input: keyboard pad 0x%04x", unsigned(inputs));
        s_logged = inputs;
    }
    return inputs;
}

PadSample readPad()
{
    PadSample sample;
    memset(&sample, 0, sizeof(sample));
    const uint32_t typed = keyboardInputs();
    openPad();
    if (!s_pad)
    {
        sample.inputs = typed;
        return sample;
    }
    SDL_GameControllerUpdate();

    auto held = [](SDL_GameControllerButton button) { return SDL_GameControllerGetButton(s_pad, button) != 0; };
    const bool a = held(SDL_CONTROLLER_BUTTON_A), b = held(SDL_CONTROLLER_BUTTON_B);
    const bool x = held(SDL_CONTROLLER_BUTTON_X), y = held(SDL_CONTROLLER_BUTTON_Y);
    uint32_t inputs = typed & ~(bit(DpadUp) | bit(DpadDown) | bit(DpadLeft) | bit(DpadRight));
    if (s_swapAB ? b : a) inputs |= bit(Cross);
    if (s_swapAB ? a : b) inputs |= bit(Circle);
    if (s_swapXY ? y : x) inputs |= bit(Square);
    if (s_swapXY ? x : y) inputs |= bit(Triangle);
    if (held(SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  inputs |= bit(L);
    if (held(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) inputs |= bit(R);
    if (SDL_GameControllerGetAxis(s_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > TriggerOn)  inputs |= bit(RearLeft);
    if (SDL_GameControllerGetAxis(s_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > TriggerOn) inputs |= bit(RearRight);
    if (held(SDL_CONTROLLER_BUTTON_BACK))  inputs |= bit(Select);
    if (held(SDL_CONTROLLER_BUTTON_START)) inputs |= bit(Start);
    uint32_t dpad = typed & (bit(DpadUp) | bit(DpadDown) | bit(DpadLeft) | bit(DpadRight));
    if (held(SDL_CONTROLLER_BUTTON_DPAD_UP))    dpad |= bit(DpadUp);
    if (held(SDL_CONTROLLER_BUTTON_DPAD_DOWN))  dpad |= bit(DpadDown);
    if (held(SDL_CONTROLLER_BUTTON_DPAD_LEFT))  dpad |= bit(DpadLeft);
    if (held(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) dpad |= bit(DpadRight);
    float lx = axisValue(SDL_CONTROLLER_AXIS_LEFTX), ly = axisValue(SDL_CONTROLLER_AXIS_LEFTY);
    sample.sticks[2] = axisValue(SDL_CONTROLLER_AXIS_RIGHTX);
    sample.sticks[3] = axisValue(SDL_CONTROLLER_AXIS_RIGHTY);

    static const bool s_dpadAndStick = [] {
        const bool on = pf::Config::getBool("dpad_and_stick", true);
        if (on)
            pf::logInfo("input: dpad_and_stick on (d-pad and left stick both steer and navigate menus)");
        return on;
    }();

    const bool select = (inputs & bit(Select)) != 0;
    // Select + Start held: quit.
    if (select && (inputs & bit(Start)))
    {
        const Uint32 now = SDL_GetTicks();
        if (!s_quitSince)
            s_quitSince = now ? now : 1;
        else if (!s_quitting && now - s_quitSince >= QuitHoldMs)
            requestQuit();
    }
    else
    {
        s_quitSince = 0;
    }
    // Select + R1: swap (only when dpad_and_stick=off); Select + L1: overlay. Once per press.
    const bool comboR = select && (inputs & bit(R));
    if (comboR && !s_comboR && !s_dpadAndStick)
    {
        s_swapped = !s_swapped;
        s_stickDirs = 0;
        pf::logInfo("input: %s", s_swapped ? "the d-pad steers, the left stick moves the d-pad" : "d-pad and stick as normal");
    }
    s_comboR = comboR;
    const bool comboL = select && (inputs & bit(L));
    if (comboL && !s_comboL)
        pf::gxm::Device::get().toggleFps();
    s_comboL = comboL;

    auto dir = [](uint32_t dirs, Input input, float v) {
        const bool on = (dirs & bit(input)) ? v > SwapOff : v > SwapOn;
        return on ? bit(input) : 0u;
    };
    if (s_dpadAndStick)
    {
        s_stickDirs = dir(s_stickDirs, DpadLeft, -lx) | dir(s_stickDirs, DpadRight, lx)
                    | dir(s_stickDirs, DpadUp, -ly) | dir(s_stickDirs, DpadDown, ly);
        sample.stickDirs = s_stickDirs;
        const float dx = float((dpad & bit(DpadRight)) ? 1 : 0) - float((dpad & bit(DpadLeft)) ? 1 : 0);
        if (dx != 0.0f)
        {
            lx = dx;
            ly = 0.0f;
        }
    }
    else if (s_swapped)
    {
        // The left stick drives the d-pad, with hysteresis, and the d-pad gives full stick deflection.
        s_stickDirs = dir(s_stickDirs, DpadLeft, -lx) | dir(s_stickDirs, DpadRight, lx)
                    | dir(s_stickDirs, DpadUp, -ly) | dir(s_stickDirs, DpadDown, ly);
        const float dx = float((dpad & bit(DpadRight)) ? 1 : 0) - float((dpad & bit(DpadLeft)) ? 1 : 0);
        const float dy = float((dpad & bit(DpadDown)) ? 1 : 0) - float((dpad & bit(DpadUp)) ? 1 : 0);
        dpad = s_stickDirs;
        lx = dx;
        ly = dy;
    }
    sample.inputs = inputs | dpad;
    sample.sticks[0] = lx;
    sample.sticks[1] = ly;
    return sample;
}

// ---- Mapper ----

static const Chord* findChord(Input input)
{
    for (const Chord& chord : s_chords)
    {
        if (chord.input == input)
            return &chord;
    }
    return nullptr;
}

Mapper::Mapper()
    :   m_previous(0)
    ,   m_chorded(0)
    ,   m_selectUsed(false)
    ,   m_selectPulseEndUs(0)
{
}

State Mapper::update(const PadSample& pad, uint64_t nowUs)
{
    State state;
    memset(&state, 0, sizeof(state));
    const uint32_t inputs = pad.inputs;
    const uint32_t pressed = inputs & ~m_previous;
    const uint32_t released = m_previous & ~inputs;
    const bool select = (inputs & bit(Select)) != 0;

    if (pressed & bit(Select))
        m_selectUsed = false;
    m_chorded &= inputs;
    for (int input = 0; input < InputCount; ++input)
    {
        if (!(pressed & bit(Input(input))) || input == Select || !select)
            continue;
        const Chord* chord = findChord(Input(input));
        if (!chord)
            continue;
        m_chorded |= bit(Input(input));
        m_selectUsed = true;
        if (chord->ime)
            state.openIme = true;
    }
    if ((released & bit(Select)) && !m_selectUsed)
        m_selectPulseEndUs = nowUs + s_tapUs;
    m_previous = inputs;

    const uint32_t normal = inputs & ~m_chorded;
    for (const ButtonMapping& mapping : s_buttons)
    {
        if (normal & bit(mapping.input))
            state.buttons |= uint32_t(1) << mapping.button;
    }
    for (const KeyMapping& mapping : s_keys)
    {
        if (normal & bit(mapping.input))
            state.keys |= mapping.keys;
    }
    for (const Chord& chord : s_chords)
    {
        if (!(m_chorded & bit(chord.input)))
            continue;
        state.keys |= chord.keys;
        if (chord.button >= 0)
            state.buttons |= uint32_t(1) << chord.button;
    }
    if (nowUs < m_selectPulseEndUs)
        state.buttons |= uint32_t(1) << s_selectTapButton;

    state.stickDirs = pad.stickDirs;
    state.axes[AxisX] = pad.sticks[0];
    state.axes[AxisY] = pad.sticks[1];
    state.axes[AxisZ] = 0.0f;
    state.axes[AxisRz] = pad.sticks[3];

    // Hat 0 follows the d-pad: hundredths of a degree clockwise from up, -1 when centred.
    const bool up = normal & bit(DpadUp), down = normal & bit(DpadDown);
    const bool left = normal & bit(DpadLeft), right = normal & bit(DpadRight);
    const int dy = (down ? 1 : 0) - (up ? 1 : 0);
    const int dx = (right ? 1 : 0) - (left ? 1 : 0);
    static const int s_angles[3][3] = { { 31500, 0, 4500 }, { 27000, -1, 9000 }, { 22500, 18000, 13500 } };
    state.pov = s_angles[dy + 1][dx + 1];

    // Hat 1 follows the right stick: the nearest of 8 directions past half deflection.
    const float rx = pad.sticks[2], ry = pad.sticks[3];
    state.rightStick[0] = rx;
    state.rightStick[1] = ry;
    state.rightPov = -1;
    if (rx * rx + ry * ry > s_rightHatThreshold * s_rightHatThreshold)
    {
        const float degrees = std::atan2(rx, -ry) * 57.29578f;
        const int sector = int(std::lround(degrees / 45.0f) + 8) % 8;
        state.rightPov = sector * 4500;
    }
    return state;
}

// ---- Stick shaping ----

void shapeStick(float x, float y, uint32_t deadZone, uint32_t saturation, float* outX, float* outY)
{
    const float dead = std::fmax(s_stickDeadZone, float(deadZone) / 10000.0f);
    const float full = std::fmin(s_stickSaturation, float(saturation) / 10000.0f);
    const float magnitude = std::sqrt(x * x + y * y);
    if (magnitude <= dead)
    {
        *outX = 0.0f;
        *outY = 0.0f;
        return;
    }
    const float t = full > dead ? std::fmin(1.0f, (magnitude - dead) / (full - dead)) : 1.0f;
    const float scale = (s_stickLinear * t + (1.0f - s_stickLinear) * t * t * t) / magnitude;
    *outX = std::fmax(-1.0f, std::fmin(1.0f, x * scale));
    *outY = std::fmax(-1.0f, std::fmin(1.0f, y * scale));
}

}}
