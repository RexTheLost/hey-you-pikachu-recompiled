// The title screen's painted garden replaced by the game's real 3D Front Yard (see vr_yard.cpp).
#pragma once
#include <cstdint>

namespace hyp::vr_yard {
    void set_enabled(bool on);      // VR turns it on; HYP_YARD_TITLE=1/0 forces it on/off (any build)
    bool enabled();
    // Called with each frame's display list before RT64 runs it; patches the title frame. True if patched.
    bool inject(uint8_t* rdram, uint32_t dl_addr);
}
