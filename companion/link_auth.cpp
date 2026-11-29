#include "link_auth.h"

namespace aum {

Sha256Digest ScreenProof(std::string_view code, const LinkNonce& challenge, const LinkNonce& nonce) {
    return HmacSha256(code, {AsBytes(kScreenProofLabel), challenge, nonce});
}

Sha256Digest PcProof(std::string_view code, const LinkNonce& nonce, const LinkNonce& challenge) {
    return HmacSha256(code, {AsBytes(kPcProofLabel), nonce, challenge});
}

}  // namespace aum
