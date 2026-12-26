#pragma once

/// @file OfficialRooms.h
/// @brief The ed3k rooms every client shows without a search. The one list for the core
/// (Ed3kRoomDirectory) and the phone app's chat-only mode (libs/qDonkey compiles it too).

#include <array>

namespace eMule {

struct OfficialRoom {
    const char* key;     ///< `key=…&id=…` of its public link
    const char* title;   ///< shown until its room info is here
    const char* about;
    bool moderated;
};

inline constexpr std::array kOfficialRooms{
    OfficialRoom{"key=b62rvpi4oawzn7o54efqj34k5s5d66k2yalveabg6u653pgkc7jq&id=h2id42fprwhvs",
                 "eMuleQt official", "eMuleQt talk and support", true},
};

} // namespace eMule
