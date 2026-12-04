#pragma once
#include <QString>

// Held-key seek shaping for slow-stream playback (YouTube over throttled
// WiFi, Plex HLS transcodes).
//
// InputManager synthesizes 10 presses/s while a direction is held. Firing one
// mpv seek per press backlogs the demuxer — measured on the Pi: 1.3-9.5 s per
// video seek, 22 s from first press to resumed playback.
//
// Policy (owner decision 2026-11-20: the playback-speed ramp was an unrequested
// feature and is gone; hold rate capped 2026-12-03):
//   RIGHT hold   -> one +10 s relative+exact seek per coalesce window (~400 ms).
//   LEFT hold    -> one -10 s seek per coalesce window (~400 ms).
//   UP/DOWN      -> pass through on tap (the lua forced bindings open the mpv
//                   OSC menu); repeats dropped so a held key cannot machine-gun
//                   the menu. #128: the ±60 s vertical seek repurposing was an
//                   unrequested behavior change — the menu is the owner's
//                   contract for these keys.
//   taps         -> single relative+exact seek (10 s horizontal).
//   other keys   -> pass through on tap; repeats dropped (pause/quit must not
//                   machine-gun either).
//
// A hold repeats the TAP STEP once per window; it never sums the synthesized
// ticks. Summing them put a 40 s jump in every 400 ms flush — 100 s of
// programme per second of hold. On the Pi a 3 s hold ran a 15 s position to
// 6:05 and drained the demuxer cache at every hop, so the picture advanced in
// frozen 40 s steps. One step per window is ~25 s/s: steerable, and still far
// below the 10 seeks/s machine-gun this seam exists to prevent.
//
// Pure logic, no timers: the owner drives flush() from a QTimer and consults
// flushTimerWanted() after every event. Unit-tested in SeekHoldPolicyTest.
class SeekHoldPolicy {
public:
    struct Command {
        enum Kind { None, Seek, Key };
        Kind kind = None;
        double value = 0.0;   // Seek: seconds, relative+exact.
        QString key;          // Key: mpv key name to pass through unchanged.
    };

    Command press(const QString &key, bool autoRepeat);
    Command release(const QString &key);
    Command flush();          // coalesce timer fired
    bool flushTimerWanted() const { return m_rightPending || m_leftPending; }
    void reset();

    static constexpr double kTapStepSec      = 10.0;
    static constexpr int    kCoalesceFlushMs = 400;

private:
    // One step owed per direction. A repeat sets the flag, the flush spends it
    // and clears it, so N ticks inside one window still move one 10 s step.
    bool m_rightPending = false;
    bool m_leftPending  = false;
};
