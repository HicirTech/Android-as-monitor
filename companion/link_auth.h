#pragma once

#include "digest.h"

#include "../shared/stream_protocol.h"

#include <array>
#include <string_view>

namespace aum {

using LinkNonce = std::array<std::uint8_t, kChallengeBytes>;

// What each end of a link from the network sends to show that it holds the screen's pairing code, as stream_protocol.h describes.
// The label and the order of the two nonces differ, so that neither proof can be played back as the other.
Sha256Digest ScreenProof(std::string_view code, const LinkNonce& challenge, const LinkNonce& nonce);
Sha256Digest PcProof(std::string_view code, const LinkNonce& nonce, const LinkNonce& challenge);

}  // namespace aum
