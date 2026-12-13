// Instruction selection: the IR of one function becomes machine instructions
// with virtual registers.

#pragma once

#include <string>

#include "backend/Machine.h"
#include "backend/Target.h"

namespace backend {

bool selectFunction(ir::Module &module, ir::Function &fn, TargetInfo &target,
                    MFunction &out, std::string &error);

} // namespace backend
