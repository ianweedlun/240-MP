// YT-AUTH-EXPIRES-CAST-UB-01 pinned oracle fragments.
//
// Both bodies below are BYTE-VERBATIM from the unfixed dev tip 831b9b3c
// (and its pin base 7703a5e — line text is unchanged, only line numbers
// shifted by +13). Anchor-extracted sha256:
//   cast      YouTubeBackend.cpp:1899 -> 1b3f4d0a580baa01943e2cd4e19f9941d2da33c6f73ce67d327ec90bc898288d
//   accessExpired  YtAuthGate.h:43-48 -> c9ce4c1e2464e57a3be20b581b44eb62d5a14252460d583f7830a3f12a77d91d
// This file is an oracle, never a product target. Do not update it when the
// fix lands; check_gate.py fails loudly on any edit.

void GateState::loadBlock()
{
    m_accessExpiresEpoch  = static_cast<qint64>(doc.value(QStringLiteral("expires")).toDouble());
}

namespace ytauth {
inline constexpr qint64 kAuthSlackS = 120; // refresh this far before nominal expiry
// expiresEpoch 0 (or negative) = unknown TTL — treat as never expired, the
// legacy "no expiry recorded" state from paired-auth docs.
inline constexpr bool accessExpired(qint64 expiresEpoch, qint64 nowSecs)
{
    return expiresEpoch > 0 && nowSecs + kAuthSlackS >= expiresEpoch;
}
} // namespace ytauth
