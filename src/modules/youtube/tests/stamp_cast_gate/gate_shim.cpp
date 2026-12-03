#include "gate_shim.h"

// Injected wall clock for the pinned restamp wrapper below. The driver sets
// this once at startup so RED and GREEN use the same NOW for their fixtures.
qint64 g_now = 0;

// Byte-verbatim pinned pre-fix blocks; never edit. check_gate.py asserts each
// anchor-extracted block sha256 and the whole-file sha256 before trusting RED.
#include "pinned_fragments.inc"
