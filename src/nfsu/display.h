#ifndef NFSU_DISPLAY_H_
#define NFSU_DISPLAY_H_

// Motion Blur display setting (MOTIONBLUR, [0x700E98], saved in the profile with the other display settings): 0 off,
// 1 on, 2 enhanced. The game draws its motion blur for any value other than 0; with 2 the renderer draws it enhanced
// (Device::motionBlurQuad). The Motion Blur row of Customize Display Settings (PC_customize_graphics.fng) cycles
// Off / On / Enhanced (native sub_416a10, sub_4169b0 in display.cpp; the limit of the setting is raised to 2 by
// PATCHES 0x410C3E in generate.py). The default settings (native sub_410a00) have Motion Blur off.
//
// Anti-Aliasing display setting (the BPP setting [0x700E6C], saved in the profile as BPP and read by no game code):
// 2 is msaa 2x, 4 is 4x, any other value off (a profile from before has BPP 32: off). With widescreen=on the
// Resolution row of the Display Settings screen (PC_graphics.fng) is the Anti-Aliasing row and cycles Off / 2x / 4x
// (native sub_415120, sub_4151c0); RES is left as it is. The default settings have it off. The cfg key msaa, when
// the file has it, is used in place of the setting.

// Frame Rate cap (PortMaster GLES: slot of SOUNDENABLE [0x700EB8], read by no game code; saved in the profile with
// the other display settings): 30, 60, 90 or 120 fps. On non-Vita builds with widescreen=on the Resolution row of
// Display Settings (PC_graphics.fng) is the Frame Rate row and cycles 30 FPS / 60 FPS / 90 FPS / 120 FPS (the GLES
// backend does not support MSAA). Values outside {30, 60, 90, 120} (including a prior profile's 1) fall back to
// cfg frame_rate (default 30).

#include <lib/winapp.h>
#include <cstdint>

namespace nfsu
{

// Updates the car reflection cube-face schedule (0x40AD60 copy) for the active target frame rate.
void setEnvmapScheduleForFps(uint32_t fps);

namespace display
{

// Game thread, before each frame is rendered: the renderer draws the frame's motion blur enhanced when the setting
// is 2, and multisamples with the Anti-Aliasing setting (or cfg msaa) from this frame on. With Motion Blur or Light
// Streaks on and their render targets not made, the guest releases and makes them again (0x40CCE0, 0x40CB80).
void frame(win32::WinApplication* app, x86::CPU& cpu);

// Draw Distance (the port's setting in the slot of FOG [0x700E94], which no game code reads; saved in the profile with
// the other display settings): 1 (or 0) is the game's distance, 2..6 shorter. FOG's limit [0x701060], 0 in the exe,
// is raised to 6. The Animated Texture row of Customize Display Settings shows and steps it as Draw Distance (100%,
// 85%, 70%, 60%, 50%, 40%); the game's own Fog row stays hidden by its package, and the Animated Texture setting keeps
// the value the Details preset gave it. The scenery culler (cull.cpp) drops an object once its size on screen times
// the scale falls below its last level of detail's threshold: small and medium objects go at that fraction of their
// usual distance, while buildings, the road and the skyline stay.
double drawDistanceScale();

// Start-up, before the settings are read: the Draw Distance row's limit (6 levels).
void init();

// Active target frame rate (30, 60, 90 or 120).
uint32_t currentFrameRate();

}}

#endif
