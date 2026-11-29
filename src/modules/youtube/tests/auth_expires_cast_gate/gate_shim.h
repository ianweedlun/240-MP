#pragma once
// RED arm only: minimal GateState stand-in so the byte-pinned pre-fix cast
// links without the whole YouTubeBackend QObject. The pinned accessExpired
// predicate from pinned_fragments.inc is the RED consumer; the case table is
// shared with GREEN via cases.h.
#include "cases.h"

#include <QJsonObject>
#include <QString>

struct GateState {
    QJsonObject doc;
    qint64 m_accessExpiresEpoch = 0;

    void loadBlock();
};
