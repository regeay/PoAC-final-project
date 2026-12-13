// Translates the annotated AST to LLVM IR.
//
// The IR is kept in the simple "alloca form" that clang -O0 produces: every
// variable lives in a stack slot or a global, values are unnamed temporaries,
// and there are no phi nodes.  && and || are translated to branches so that
// they short-circuit; used as a value, a condition stores 0 or 1 into a
// temporary slot.  Constant expressions are folded.

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "frontend/AST.h"
#include "frontend/SymbolTable.h"
#include "frontend/SysYTypes.h"
#include "ir/IR.h"
#include "ir/IRBuilder.h"

namespace sysy {

class IRGenerator {
public:
  IRGenerator(SymbolTable &symbols, TypeTable &types, ir::Module &module);

  // Generates the whole module.  Call only when semantic analysis found no
  // errors: the annotated AST is trusted without further checks.
  void generate(CompUnit &unit);

private:
  ir::Type *irType(const Type *type);
  ir::Type *irArrayType(const std::vector<int> &dims);

  // Builds the initializer of an array from its row-major element values,
  // consuming as many values as the array has elements.
  ir::Constant *buildArrayConstant(const std::vector<int> &dims,
                                   const std::vector<int32_t> &values,
                                   size_t &cursor);
  // Defines the constant table holding an initialized array.
  ir::GlobalVariable *defineArrayConstant(const VarDef &def,
                                          const std::vector<int32_t> &values);
  // Row-major element values of an initialized array when every initializer
  // is a compile-time constant.
  std::optional<std::vector<int32_t>> constantValues(const VarDef &def);

  void declareRuntime();
  void genGlobalDecl(Decl &decl);
  void genFuncDef(FuncDef &func);
  void genLocalDecl(Decl &decl);
  void genLocalArrayInit(const VarDef &def);
  void genBlock(Block &block);
  void genStmt(Stmt &stmt);

  // Evaluates an expression to an i32 value.
  ir::Value *genExpr(Expr &expr);
  // Emits code that branches to ifTrue or ifFalse according to the value of
  // the condition.
  void genCond(Expr &cond, ir::Block *ifTrue, ir::Block *ifFalse);
  // Address of the object (or array part) that an lvalue designates.
  ir::Value *genLValAddress(VarRef &ref);
  ir::Value *genCall(CallExpr &call);

  SymbolTable &symbols_;
  TypeTable &types_;
  ir::Module &module_;
  ir::Builder builder_;

  // Stack of enclosing loops: the block that re-tests the condition and the
  // block that follows the loop.
  struct Loop {
    ir::Block *cond;
    ir::Block *end;
  };
  std::vector<Loop> loops_;
  std::string currentFunction_;
};

} // namespace sysy
