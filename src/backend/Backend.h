// Back end: LLVM IR to 32-bit x86 MASM assembly.
//
// The back end is a separate stage that only sees IR.  Its input is the
// module that the front end produced, or the text of any .ll file with the
// same content; optimizeModule() rewrites the IR in place and emitMasm()
// lowers the result.

#pragma once

#include <string>

#include "ir/IR.h"

namespace backend {

// Runs the middle-end passes: control-flow simplification, promotion of
// stack slots to registers (SSA construction), constant propagation,
// instruction combining, value numbering and dead code elimination.
void optimizeModule(ir::Module &module);

// Lowers the module to MASM text for the 32-bit cdecl ABI.  The SysY entry
// function "main" becomes the global symbol bagel$entry.  Returns false and
// sets `error` for IR that is outside the supported subset.
bool emitMasm(ir::Module &module, std::string &out, std::string &error);

} // namespace backend
