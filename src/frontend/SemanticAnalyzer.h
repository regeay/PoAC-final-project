// Semantic analysis: resolves names, checks types, and annotates the AST.
//
// After analyze() every expression carries its type (Expr::type), every
// variable reference points to its symbol (VarRef::symbol), every call points
// to its function (CallExpr::symbol), and every declarator carries its type,
// symbol and flattened initializer (VarDef).  The IR generator relies on all
// of that and does no checking of its own.

#pragma once

#include "frontend/AST.h"
#include "frontend/Diagnostics.h"
#include "frontend/SymbolTable.h"
#include "frontend/SysYTypes.h"

namespace sysy {

class SemanticAnalyzer {
public:
  SemanticAnalyzer(TypeTable &types, Diagnostics &diagnostics);

  // Analyzes the unit.  The returned table owns every symbol and stays valid
  // for the whole compilation.
  SymbolTable &analyze(CompUnit &unit);

private:
  void declareBuiltins();
  void checkDecl(Decl &decl);
  void checkFuncDef(FuncDef &func);
  void checkBlockItems(Block &block);
  void checkStmt(Stmt &stmt);
  void checkExpr(Expr &expr);
  void checkVarRef(VarRef &ref);
  void checkCall(CallExpr &call);

  // Requires the expression to be an int scalar and reports otherwise.  A bad
  // expression is repaired to type int so that later checks can go on.
  void requireInt(Expr &expr, const std::string &role);

  // Evaluates an array dimension and reports when it is not a compile-time
  // non-negative integer; problem dimensions come back as 1.
  int checkDimension(Expr &expr);

  // Flattens a brace initializer for `type` into out[base .. base + N), where
  // N is the number of int elements of the type.  Each element gets the
  // expression that initializes it, or null when it is left at zero.  This is
  // C's rule: a scalar item fills the next element, a braced item fills the
  // next sub-object of the current level, and whatever is left over is zero.
  void flattenInit(const Type *type, InitVal &init, int64_t base,
                   std::vector<Expr *> &out);

  // Consume elements from a shared list when an array's braces are omitted.
  // Inner braced lists still initialize sub-objects at their own level.
  void flattenInitElements(const Type *type, InitVal &list, size_t &next,
                           int64_t base, std::vector<Expr *> &out);

  TypeTable &types;
  Diagnostics &diag;
  SymbolTable symbols;
  FunctionSymbol *currentFunction = nullptr;
  int loopDepth = 0;
};

} // namespace sysy
