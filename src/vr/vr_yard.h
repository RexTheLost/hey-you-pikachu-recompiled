// The title screen's painted garden replaced by the game's real 3D Front Yard (see vr_yard.cpp), and in VR
// a play area: the player stands in the yard and can grab, carry and throw food, balls and vegetables.
#pragma once
#include <cstdint>

namespace hyp::vr_yard {
    // Title world (the title camera's coordinates): the yard's ground height, the point on the ground under
    // the title camera (where the VR player stands, facing +X), and the title camera -> world matrix
    // (row vectors; the title camera is fixed: same in every title frame).
    constexpr float GROUND_Y = 2.569f;
    constexpr float STAND_ORIGIN[3] = { 20.0065f, GROUND_Y, 40.0099f };
    constexpr float TITLE_CAMERA_TO_WORLD[16] = {
        0.0f,       0.0f,       1.0f,       0.0f,
        -0.124035f, 0.992278f,  0.0f,       0.0f,
        -0.992303f, -0.123831f, 0.0f,       0.0f,
        20.006521f, 4.996223f,  40.009861f, 1.0f };
    constexpr float STAND_EYE_HEIGHT_M = 1.6f;      // eyes above the yard ground at the recentre pose

    struct Hand {
        bool valid = false;
        float pos[3] = {};      // title world
        bool grab = false;      // grip or trigger held
    };

    void set_enabled(bool on);      // VR turns it on; HYP_YARD_TITLE=1/0 forces it on/off (any build)
    bool enabled();
    bool title_active();            // enabled and the title is showing (stage 19)
    void set_hands(const Hand hands[2], float units_per_metre);     // VR, every input update at the title
    void debug_toss(int item, float vx, float vy, float vz);        // HYP_CONTROL "yardtoss": throw an item (m/s)
    // Called with each frame's display list before RT64 runs it; patches the title frame. True if patched.
    bool inject(uint8_t* rdram, uint32_t dl_addr);
}
