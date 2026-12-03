#ifndef LIB_GAMEPAD_H_
#define LIB_GAMEPAD_H_

#include <lib/controls.h>
#include <lib/winapp.h>

namespace win32
{

enum InputType
{
    InputType_Keyboard,
    InputType_Mouse,
    InputType_Gamepad
};

// A DirectInput device.
class Input : public GenericResource
{
public:
    virtual x86::reg32 getButtonCount() const;
    virtual x86::reg32 getAxesCount() const;
    // DIDEVICEINSTANCE / DIDEVCAPS dwDevType, as DirectInput 7 and as DirectInput 8 report it.
    virtual x86::reg32 getDeviceType() const = 0;
    virtual x86::reg32 getDeviceType8() const = 0;
};

// The synthesized keyboard: the keys the pad holds (controls.cpp) and text typed from the on-screen keyboard.
class Keyboard : public Input
{
public:
    virtual x86::reg32 getButtonCount() const;
    virtual x86::reg32 getDeviceType() const;
    virtual x86::reg32 getDeviceType8() const;
    // GetDeviceState: 0x80 at the DirectInput code of each key down.
    static void getState(x86::reg8 (&keys)[256]);
};

// No mouse is attached: it reports no motion and no buttons.
class Mouse : public Input
{
public:
    virtual x86::reg32 getButtonCount() const;
    virtual x86::reg32 getAxesCount() const;
    virtual x86::reg32 getDeviceType() const;
    virtual x86::reg32 getDeviceType8() const;
};

// The Vita controller as DirectInput joystick 0; layout in controls.cpp.
class Gamepad : public Input
{
public:
    // DirectInput axis properties (DIPROP_RANGE, DIPROP_DEADZONE, DIPROP_SATURATION).
    struct AxisProperties
    {
        x86::sreg32 min;
        x86::sreg32 max;
        x86::reg32  deadZone;   // 0..10000 of the distance from the centre
        x86::reg32  saturation;
    };

    explicit Gamepad(x86::reg32 gamepadIndex);
    ~Gamepad();

    virtual x86::reg32 getButtonCount() const;
    virtual x86::reg32 getAxesCount() const;
    virtual x86::reg32 getDeviceType() const;
    virtual x86::reg32 getDeviceType8() const;
    x86::reg32 index() const { return m_index; }

    static x86::reg32 getCount();

    // Guest threads with the execution lock held.
    AxisProperties& axisProperties(controls::Axis axis) { return m_axisProperties[axis]; }

    // Joystick buttons, axes and hats 0 and 1 now, axes shaped with this device's properties and scaled to their
    // ranges.
    void getState(x86::reg32* buttons, x86::sreg32 (&axes)[controls::AxisCount], int* pov, int* rightPov);

    // Game code run at each getState on the guest thread (execution lock held) with the buttons and hats about to
    // be reported, which it may change, the right stick shaped as a whole (-1..1, y down), and the left stick's
    // digital directions for menu navigation. Set once before the game starts.
    typedef void (*PollHook)(x86::reg32* buttons, int* pov, int* rightPov, float rightX, float rightY,
                             uint32_t stickDirs);
    static void setPollHook(PollHook hook);

    // Input pump: reads the pad, posts the key changes as window messages and runs the on-screen keyboard. Called
    // by the message loop, at each presented frame and at each poll. Any thread.
    static void updateKeys();

    // A text field of the game is being edited and holds text (ASCII; any thread; called again while it lasts). The
    // first call of a field opens the on-screen keyboard with that text. Confirmed text replaces the field's (End,
    // one Backspace per character, then letters, digits and extraChars, at most maxLength) and ends with Enter. A
    // cancel, or Circle while the keyboard is closed, types Escape when the field is cancellable, else empties the
    // field and types Enter. Cross while the keyboard is closed opens it again.
    static void editText(const char* title, const char* text, uint32_t maxLength, const char* extraChars,
                         bool cancellable);
    // Ends the edit of the field: a keyboard still open for it closes without typing.
    static void endTextEdit();

private:
    x86::reg32      m_index;
    AxisProperties  m_axisProperties[controls::AxisCount];
};

}

#endif
