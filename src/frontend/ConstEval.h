// Compile-time evaluation of constant expressions.

#pragma once

#include <cstdint>
#include <optional>

#include "frontend/AST.h"

namespace sysy {

// Evaluates an expression at compile time.  Returns nullopt when the
// expression is not a constant expression: it uses a non-const variable, calls
// a function, or divides by zero.  Arithmetic wraps around at 32 bits, just as
// it does at run time, so folding never changes what a program computes.
std::optional<int32_t> evalConst(const Expr *expr);

} // namespace sysy
