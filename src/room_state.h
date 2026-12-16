// What every client knows about its room: enough to host it.
// Used for host migration - the successor seeds its Host with this.
#pragma once

#include <cstdint>
#include <vector>

#include "protocol.h"

struct RoomState {
    struct NoteState {
        uint32_t id = 0, creator = 0, moveSeq = 0;
        wb::Point pos;
    };
    std::vector<wb::Stroke> strokes;  // in the host's (canonical) order
    std::vector<NoteState> notes;     // z-order, bottom first
    uint32_t maxRank = 0;             // highest join rank seen so far
};
