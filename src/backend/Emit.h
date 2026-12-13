// Expansion of allocated machine instructions to x86 and the MASM text.

#pragma once

#include <string>

#include "backend/Machine.h"
#include "backend/RegAlloc.h"
#include "backend/Target.h"

namespace backend {

// Appends the assembly of one function to `out`; labels count on from
// `nextLabel`.
bool emitFunction(ir::Module &module, ir::Function &fn, TargetInfo &target,
                  std::string &out, int &nextLabel, std::string &error);

} // namespace backend
