#include "frontend/ConstEval.h"

#include "frontend/SymbolTable.h"

namespace sysy {

namespace {

// Reduces a 64-bit intermediate result to a wrapped 32-bit value.
int32_t wrap(int64_t value) {
  return static_cast<int32_t>(static_cast<uint32_t>(value));
}

} // namespace

std::optional<int32_t> evalConst(const Expr *expr) {
  switch (expr->kind) {
  case Expr::Kind::IntLiteral:
    return static_cast<const IntLiteral *>(expr)->value;

  case Expr::Kind::VarRef: {
    const auto *ref = static_cast<const VarRef *>(expr);
    const Symbol *symbol = ref->symbol;
    if (!symbol || !symbol->isConst)
      return std::nullopt;
    // Only a fully indexed const array element has a compile-time value.
    const std::vector<int> dims = arrayDims(symbol->type);
    if (ref->indices.size() != dims.size())
      return std::nullopt;
    int64_t index = 0;
    for (size_t k = 0; k < dims.size(); ++k) {
      std::optional<int32_t> subscript = evalConst(ref->indices[k].get());
      if (!subscript)
        return std::nullopt;
      index = index * dims[k] + *subscript;
    }
    if (dims.empty())
      return symbol->hasValue ? std::optional<int32_t>(symbol->value)
                              : std::nullopt;
    if (index < 0 || static_cast<uint64_t>(index) >= symbol->elems.size())
      return std::nullopt;
    return symbol->elems[static_cast<size_t>(index)];
  }

  case Expr::Kind::Unary: {
    const auto *unary = static_cast<const UnaryExpr *>(expr);
    std::optional<int32_t> value = evalConst(unary->operand.get());
    if (!value)
      return std::nullopt;
    switch (unary->op) {
    case Operator::Pos:
      return *value;
    case Operator::Neg:
      return wrap(-static_cast<int64_t>(*value));
    case Operator::Not:
      return *value == 0 ? 1 : 0;
    default:
      return std::nullopt;
    }
  }

  case Expr::Kind::Binary: {
    const auto *binary = static_cast<const BinaryExpr *>(expr);
    std::optional<int32_t> lhs = evalConst(binary->lhs.get());
    if (!lhs)
      return std::nullopt;

    // && and || short-circuit: when the left operand already decides the
    // result, the right one is never evaluated.
    if (binary->op == Operator::And && *lhs == 0)
      return 0;
    if (binary->op == Operator::Or && *lhs != 0)
      return 1;

    std::optional<int32_t> rhs = evalConst(binary->rhs.get());
    if (!rhs)
      return std::nullopt;

    const int64_t a = *lhs;
    const int64_t b = *rhs;
    switch (binary->op) {
    case Operator::Add:
      return wrap(a + b);
    case Operator::Sub:
      return wrap(a - b);
    case Operator::Mul:
      return wrap(a * b);
    case Operator::Div:
      if (b == 0)
        return std::nullopt; // traps at run time
      return b == -1 ? wrap(-a) : wrap(a / b);
    case Operator::Rem:
      if (b == 0)
        return std::nullopt;
      return b == -1 ? 0 : wrap(a % b);
    case Operator::Lt:
      return a < b ? 1 : 0;
    case Operator::Gt:
      return a > b ? 1 : 0;
    case Operator::Le:
      return a <= b ? 1 : 0;
    case Operator::Ge:
      return a >= b ? 1 : 0;
    case Operator::Eq:
      return a == b ? 1 : 0;
    case Operator::Ne:
      return a != b ? 1 : 0;
    case Operator::And:
      return *rhs != 0 ? 1 : 0;
    case Operator::Or:
      return *rhs != 0 ? 1 : 0;
    default:
      return std::nullopt;
    }
  }

  case Expr::Kind::Call:
    return std::nullopt;
  }
  return std::nullopt;
}

} // namespace sysy
