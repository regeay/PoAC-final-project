// Operator helpers shared by the front-end passes.

#include "frontend/AST.h"

namespace sysy {

Operator swapOperands(Operator op) {
  switch (op) {
  case Operator::Lt:
    return Operator::Gt;
  case Operator::Gt:
    return Operator::Lt;
  case Operator::Le:
    return Operator::Ge;
  case Operator::Ge:
    return Operator::Le;
  default:
    return op;
  }
}

Operator negateOperator(Operator op) {
  switch (op) {
  case Operator::Lt:
    return Operator::Ge;
  case Operator::Gt:
    return Operator::Le;
  case Operator::Le:
    return Operator::Gt;
  case Operator::Ge:
    return Operator::Lt;
  case Operator::Eq:
    return Operator::Ne;
  case Operator::Ne:
    return Operator::Eq;
  default:
    return op;
  }
}

bool isComparison(Operator op) {
  return op == Operator::Lt || op == Operator::Gt || op == Operator::Le ||
         op == Operator::Ge || op == Operator::Eq || op == Operator::Ne;
}

bool isLogical(Operator op) {
  return op == Operator::And || op == Operator::Or;
}

const char *operatorName(Operator op) {
  switch (op) {
  case Operator::Add:
    return "+";
  case Operator::Sub:
    return "-";
  case Operator::Mul:
    return "*";
  case Operator::Div:
    return "/";
  case Operator::Rem:
    return "%";
  case Operator::Lt:
    return "<";
  case Operator::Gt:
    return ">";
  case Operator::Le:
    return "<=";
  case Operator::Ge:
    return ">=";
  case Operator::Eq:
    return "==";
  case Operator::Ne:
    return "!=";
  case Operator::And:
    return "&&";
  case Operator::Or:
    return "||";
  case Operator::Not:
    return "!";
  case Operator::Neg:
    return "-";
  case Operator::Pos:
    return "+";
  }
  return "?";
}

} // namespace sysy
