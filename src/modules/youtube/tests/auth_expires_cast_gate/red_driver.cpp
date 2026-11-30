// RED driver: one case per process (libubsan dedups identical reports from
// one source location), so the oracle attributes each diagnostic to one case.
// RED compiles only the checked-in verbatim pre-fix cast and consumer.
#include "gate_shim.h"

// Byte-verbatim pinned pre-fix cast and consumer; never edit. Included in the
// driver TU so RED compiles ONLY these checked-in blocks.
// check_gate.py asserts both anchor-extracted sha256 values before trusting RED.
#include "pinned_fragments.inc"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonValue>
#include <cstring>

namespace {

gate::Result runCase(const char *name, qint64 now)
{
    gate::Result r;
    r.name = name;
    GateState s;
    s.doc = gate::docFor(name, now);
    const bool hasRefresh = !s.doc.value(QStringLiteral("refresh")).toString().isEmpty();

    if (!std::strcmp(name, "ctrl_reload")) {
        s.doc = gate::docFor("ctrl_future", now);
        s.loadBlock();
        const qint64 first = s.m_accessExpiresEpoch;
        s.doc = gate::docFor("ctrl_past", now);
        s.loadBlock(); // must be a no-op in the product; RED shim re-reads by design
        r.reloadSame = (s.m_accessExpiresEpoch == first) ? 1 : 0;
    } else if (!std::strcmp(name, "ctrl_save_roundtrip")) {
        s.doc = gate::docFor("ctrl_future", now);
        s.loadBlock();
        QJsonObject saved;
        if (s.m_accessExpiresEpoch > 0)
            saved.insert(QStringLiteral("expires"), double(s.m_accessExpiresEpoch));
        GateState s2;
        s2.doc = saved;
        s2.loadBlock();
        r.roundTripSame = (s2.m_accessExpiresEpoch == s.m_accessExpiresEpoch) ? 1 : 0;
    } else {
        s.loadBlock();
    }

    r.epoch = s.m_accessExpiresEpoch;
    r.accepted = -1;   // pre-fix: no validation exists
    r.invalid = 0;     // pre-fix: no validity flag exists
    r.expired = ytauth::accessExpired(r.epoch, now) ? 1 : 0;
    r.signedInNoRefresh = r.expired ? 0 : 1;             // access token present
    r.signedInWithRefresh = (!r.expired || hasRefresh) ? 1 : 0;
    r.checkSigninNoRefresh = r.signedInNoRefresh;
    r.refreshArmed = -1;
    r.savedHasExpires = (r.epoch > 0) ? 1 : 0;
    return r;
}

} // namespace

int main(int argc, char **argv)
{
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const char *filter = argc > 1 ? argv[1] : nullptr;
    for (const char *name : gate::kCaseNames) {
        if (filter && std::strcmp(name, filter) != 0)
            continue;
        gate::emitResult(runCase(name, now));
    }
    return 0;
}
