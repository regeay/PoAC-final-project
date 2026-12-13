// Textual LLVM IR reader.
//
// The back end works on the IR data structures of ir/IR.h, but its input is
// text: the module that -emit-llvm writes, or an unrelated .ll file.  This
// reader turns that text back into a Module.
//
// It accepts both pointer dialects (typed "T*" and opaque "ptr") and the
// instructions a C-like integer program is made of, including phi nodes,
// switch, select, constant getelementptr expressions and the memory
// intrinsics.  Metadata, attribute groups and call attributes are skipped.
// What it does not understand (vectors, structs, floating point, exceptions)
// is reported as an error instead of being misread.

#pragma once

#include <string>

#include "ir/IR.h"

namespace ir {

class IRParser {
public:
  // Parses `text` into `module`.  On failure returns false and sets `error`
  // to a message with the line number.
  static bool parse(const std::string &text, Module &module,
                    std::string &error);

  // True when the text starts like an LLVM IR module rather than SysY source.
  static bool looksLikeIR(const std::string &text);
};

} // namespace ir
