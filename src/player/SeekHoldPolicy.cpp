#include "player/SeekHoldPolicy.h"

SeekHoldPolicy::Command SeekHoldPolicy::press(const QString &key, bool autoRepeat)
{
    Command cmd;
    if (key == QLatin1String("RIGHT")) {
        if (!autoRepeat) {
            // A fresh tap seeks now and voids any step the other direction still
            // owed, so a rewind tap can never be overridden by a queued flush.
            m_rightPending = false;
            m_leftPending  = false;
            cmd.kind = Command::Seek;
            cmd.value = kTapStepSec;
        } else {
            m_rightPending = true;   // one step per flush window, never a sum
        }
    } else if (key == QLatin1String("LEFT")) {
        if (!autoRepeat) {
            m_leftPending  = false;
            m_rightPending = false;
            cmd.kind = Command::Seek;
            cmd.value = -kTapStepSec;
        } else {
            m_leftPending = true;
        }
    } else if (!autoRepeat) {
        cmd.kind = Command::Key;
        cmd.key = key;
    }
    // Repeats of non-directional keys (ENTER/SPACE/ESC/...) are dropped.
    return cmd;
}

SeekHoldPolicy::Command SeekHoldPolicy::release(const QString &key)
{
    if (key == QLatin1String("RIGHT") || key == QLatin1String("LEFT"))
        return flush();
    return Command();
}

SeekHoldPolicy::Command SeekHoldPolicy::flush()
{
    Command cmd;
    if (m_rightPending) {
        m_rightPending = false;
        cmd.kind = Command::Seek;
        cmd.value = kTapStepSec;
    } else if (m_leftPending) {
        m_leftPending = false;
        cmd.kind = Command::Seek;
        cmd.value = -kTapStepSec;
    }
    return cmd;
}

void SeekHoldPolicy::reset()
{
    m_leftPending  = false;
    m_rightPending = false;
}
