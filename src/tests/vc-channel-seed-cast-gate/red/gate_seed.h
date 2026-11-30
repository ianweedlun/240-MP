// RED arm: the sha256-pinned pre-fix conversion from the pinned RC tip
// 7703a5e9449113603af84848248f8e4b509b3127,
// VirtualChannelsBackend.cpp:2230:
//
//   def.seed = static_cast<quint32>(o.value(QLatin1String("seed")).toDouble(channelNumber));
//
// The line below is that expression with its two inputs parameterised. Its
// sha256 is asserted by run_gate.py so the negative control cannot drift.
#pragma once

#include <QJsonValue>

inline quint32 armSeed(const QJsonValue &value, quint32 fallback)
{
    return static_cast<quint32>(value.toDouble(fallback));
}
