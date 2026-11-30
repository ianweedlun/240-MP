#include "gate_shim.h"

// RED is a shim-only arm: the byte-pinned pre-fix cast and consumer are
// compiled by red_driver.cpp, which includes pinned_fragments.inc directly.
// Nothing in this TU may redefine them.
