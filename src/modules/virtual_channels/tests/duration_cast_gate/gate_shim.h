#pragma once
// RED arm only: minimal stand-in so the byte-pinned shipped body links without
// dragging in the whole MediaServerSource QObject. MediaItem and SlotSource
// come from the real product headers, so the case map is identical on both
// sides of the gate.
#include "ChannelSchedule.h"
#include "ScheduleGenerator.h"

#include <QVariant>
#include <QVariantMap>
#include <QString>

#include <cmath>

namespace vchan {
struct MediaServerSource {
    static bool itemToMedia(const QVariantMap &m, SlotSource src, MediaItem *out);
};
} // namespace vchan
