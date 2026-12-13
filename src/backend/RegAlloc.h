// Liveness analysis and linear-scan register allocation.
//
// The instructions are numbered in the order they are laid out, and the live
// range of a virtual register is the interval from the first to the last of
// those numbers at which it is live.  The intervals are visited by their
// start; each gets a register that no active interval holds and that no
// instruction clobbers meanwhile.  Calls clobber EAX, ECX and EDX, so a
// value that lives across one ends up in EBX, ESI or EDI, or in a stack
// slot.  When no register is free, the interval that ends last is spilled.

#pragma once

#include <vector>

#include "backend/Machine.h"

namespace backend {

// Gives every virtual register of `fn` a hard register or a stack slot.
bool allocateRegisters(MFunction &fn, std::vector<VRegInfo> &info);

} // namespace backend
