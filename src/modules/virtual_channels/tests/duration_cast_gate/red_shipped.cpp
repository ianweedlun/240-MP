#include "gate_shim.h"

namespace vchan {
// itemToMedia calls airedAtMs but its return value is irrelevant to the
// duration-cast assertion, so a zero stub keeps this translation unit's link
// QtCore-only.
qint64 airedAtMs(const QString &, const QVariant &) { return 0; }

// Byte-verbatim pinned body: do not edit. Integrity is checked by check_gate.py
// (full-body and 253-275 prefix sha256) and by CMake at configure time.
#include "pinned_fragment.inc"

} // namespace vchan
