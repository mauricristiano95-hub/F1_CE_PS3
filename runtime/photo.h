// Photo Mode (hle_photo.cpp; how it works is described there). The interface to the renderers, the overlay, the input
// layer and the game hooks.
#pragma once
#include "host.h"
#include "ppu_runtime.h"

#include <string>
#include <vector>

namespace photo {
bool active();        // Photo Mode is on: the scene stands still, the pad and keyboard belong to it (any thread)
void request_toggle();   // the P key (any thread); acts in a replay or while the pause menu is open

// ---- game side (the main PPU thread)
bool ticks(PPUContext& c);              // before the frame's ticks: true = Photo Mode has the frame (0 ticks)
void car_substep(u32 car);              // a physics substep of a car starts: its pose is noted (for its velocity)
void projection(u32 matrix);            // a picture camera's projection matrix was built: lens and pixel shift
void exposure(double& target, double& adapted, float geometry, float range);   // the scene luminance (hle_exposure.cpp)
bool lua(const std::string& name, bool& value);   // os.getenv("F1CE_PHOTO:<what>") of the pause menu's patch
void pad_filter(host::PadState& s);     // what the game reads of the pad and the wheel's buttons: nothing
void wheel_filter(u32& buttons);
bool replay_latch(u32 buttons);          // Photo Mode was just left and its last button is still held: not one for the replay bar
void queue_flip(u64 n);                 // cellGcmSetFlip number n: what this frame is for Photo Mode

// ---- renderer side (the RSX thread)
struct Frame {
    enum State : u8 { OFF, LIVE, SAMPLE, HOLD };   // LIVE: shown alone; SAMPLE: averaged with those before it; HOLD: the
    State state = OFF;                             // picture is finished, the frame is not looked at
    u32 index = 0, count = 1;                      // sample number (0 = the LIVE frames) of how many
    u32 picture = 0;                               // changes with each new picture (camera or setting changed)
    float jx = 0, jy = 0;                          // where the picture was shifted, in its pixels (right, up)
};
void begin_flip(u64 n);     // the renderer reaches flip number n
const Frame& frame();       // of the flip being shown
bool skip_present();        // this sample does not need to reach the screen (the display's refresh is the limit then)
bool turbo();               // samples are being drawn: no frame limit (hle_gcm.cpp's vblank)
bool hide_draw(u32 offset, bool blend, bool depth_test);   // the game's interface (as rsx::hud_draw) is left out
bool dry_lens();            // the rain's water drops on the glass are left out (gfx_skip_program)
void lost();                // the averaged picture was lost (new size): start again
bool capture_due(u32 have);   // the picture shown (have samples) is to be saved now
void captured(std::vector<u32>&& argb, u32 w, u32 h);      // host ARGB, top row first: written as a PNG in the background

// The look: fragment shader constants (photo_glsl() in rsx_common.cpp), the picture in linear light
struct Look {
    float sharpen = 0, contrast = 1, saturation = 1, vignette = 0;
    float lift[3] = {}, grain = 0;
    float gain[3] = {1, 1, 1};
    float gamma[3] = {1, 1, 1};
};
Look look();
}  // namespace photo
