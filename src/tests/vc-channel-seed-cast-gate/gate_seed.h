// GREEN arm: the shipped product parser. Links VirtualChannelsBackend.cpp;
// no test-side reimplementation of the guard lives here.
#pragma once

#include <QJsonValue>

namespace vchan {
// Declared in VirtualChannelsBackend.cpp (the extracted, unit-testable seam).
quint32 sanitizedSeed(const QJsonValue &value, quint32 fallback);
}

inline quint32 armSeed(const QJsonValue &value, quint32 fallback)
{
    return vchan::sanitizedSeed(value, fallback);
}
