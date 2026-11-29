// expiresEpoch 0 (or negative) = unknown TTL — treat as never expired, the
// legacy "no expiry recorded" state from paired-auth docs.
inline constexpr bool accessExpired(qint64 expiresEpoch, qint64 nowSecs)
{
    return expiresEpoch > 0 && nowSecs + kAuthSlackS >= expiresEpoch;
}
