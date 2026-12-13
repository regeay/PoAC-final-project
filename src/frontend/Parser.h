// Parsing SysY source text into an AST with the ANTLR-generated parser.

#pragma once

#include <iosfwd>
#include <memory>

#include "frontend/AST.h"
#include "frontend/Diagnostics.h"
#include "ir/IR.h"

namespace sysy {

// Parses a whole SysY program.  Syntax errors go to `diag`; the result is
// null when there were any.
std::unique_ptr<CompUnit> parseSource(std::istream &in, Diagnostics &diag);

// The whole front end: parses, builds the AST, runs semantic analysis and
// generates IR into `module`.  Returns false when the program was rejected.
bool compileToIR(std::istream &in, Diagnostics &diag, ir::Module &module);

} // namespace sysy
