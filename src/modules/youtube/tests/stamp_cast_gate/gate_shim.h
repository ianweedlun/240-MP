#pragma once
// RED arm only: minimal GateState stand-in so the byte-pinned pre-fix load /
// restamp / save blocks link without the whole YouTubeBackend QObject. Real
// YtSponsorTtl.h supplies the consumer predicates; the case table is shared
// with GREEN via cases.h.
#include "cases.h"

#include <QHash>
#include <QJsonObject>
#include <QString>

struct GateState {
    QString vid;
    QJsonObject o;
    QJsonObject e;
    QHash<QString, qint64> m_sponsorFetchedAt;

    void loadBlock();
    void restampBlock();
    void saveBlock();
};
