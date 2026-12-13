#include "frontend/IRGenerator.h"

#include <algorithm>
#include <cassert>

#include "frontend/ConstEval.h"

namespace sysy {

IRGenerator::IRGenerator(SymbolTable &symbols, TypeTable &types,
                         ir::Module &module)
    : symbols_(symbols), types_(types), module_(module), builder_(module) {}

ir::Type *IRGenerator::irType(const Type *type) {
  if (type->isInt())
    return module_.i32Ty;
  if (type->isVoid())
    return module_.voidTy;
  if (type->isPointer())
    return module_.pointerTo(irType(type->elem));
  assert(type->isArray());
  return module_.arrayType(irType(type->elem), type->count);
}

ir::Type *IRGenerator::irArrayType(const std::vector<int> &dims) {
  ir::Type *type = module_.i32Ty;
  for (auto it = dims.rbegin(); it != dims.rend(); ++it)
    type = module_.arrayType(type, static_cast<uint64_t>(*it));
  return type;
}

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

ir::Constant *
IRGenerator::buildArrayConstant(const std::vector<int> &dims,
                                const std::vector<int32_t> &values,
                                size_t &cursor) {
  ir::Type *type = irArrayType(dims);
  int64_t count = 1;
  for (int dim : dims)
    count *= dim;

  const int32_t *first = values.data() + cursor;
  if (std::all_of(first, first + count, [](int32_t v) { return v == 0; })) {
    cursor += static_cast<size_t>(count);
    return module_.getZeroInit(type);
  }

  std::vector<ir::Constant *> elems;
  if (dims.size() == 1) {
    for (int64_t i = 0; i < count; ++i)
      elems.push_back(builder_.i32(first[i]));
  } else {
    const std::vector<int> inner(dims.begin() + 1, dims.end());
    for (int i = 0; i < dims[0]; ++i)
      elems.push_back(buildArrayConstant(inner, values, cursor));
  }
  cursor =
      static_cast<size_t>(first - values.data()) + static_cast<size_t>(count);
  return module_.getArray(type, std::move(elems));
}

ir::GlobalVariable *
IRGenerator::defineArrayConstant(const VarDef &def,
                                 const std::vector<int32_t> &values) {
  const std::vector<int> dims = arrayDims(def.type);
  size_t cursor = 0;
  ir::Constant *init = buildArrayConstant(dims, values, cursor);

  // A global keeps its own name; a local one gets a private constant like
  // clang's @__const.main.mult1.
  const bool isGlobal = def.symbol->isGlobal;
  std::string name =
      isGlobal ? def.name : "__const." + currentFunction_ + "." + def.name;
  return builder_.defineGlobal(name, irArrayType(dims), init, true,
                               isGlobal ? ir::Linkage::External
                                        : ir::Linkage::Private);
}

std::optional<std::vector<int32_t>>
IRGenerator::constantValues(const VarDef &def) {
  std::vector<int32_t> values(def.flatInit.size(), 0);
  for (size_t i = 0; i < def.flatInit.size(); ++i) {
    if (!def.flatInit[i])
      continue;
    std::optional<int32_t> value = evalConst(def.flatInit[i]);
    if (!value)
      return std::nullopt;
    values[i] = *value;
  }
  return values;
}

// ---------------------------------------------------------------------------
// Module level
// ---------------------------------------------------------------------------

void IRGenerator::declareRuntime() {
  ir::Type *i32 = module_.i32Ty;
  ir::Type *ptr = module_.pointerTo(i32);
  struct Builtin {
    const char *name;
    ir::Type *ret;
    std::vector<ir::Type *> params;
  };
  const Builtin builtins[] = {
      {"getint", i32, {}},
      {"getch", i32, {}},
      {"getarray", i32, {ptr}},
      {"putint", module_.voidTy, {i32}},
      {"putch", module_.voidTy, {i32}},
      {"putarray", module_.voidTy, {i32, ptr}},
  };
  for (const Builtin &builtin : builtins) {
    ir::Function *fn = builder_.getOrDeclareFunction(builtin.name, builtin.ret,
                                                     builtin.params);
    // Bind the declaration to the symbol the semantic analyzer created.
    if (FunctionSymbol *symbol = symbols_.lookupFunction(builtin.name))
      symbol->func = fn;
  }
}

void IRGenerator::generate(CompUnit &unit) {
  declareRuntime();
  for (auto &item : unit.items) {
    if (auto *func = dynamic_cast<FuncDef *>(item.get()))
      genFuncDef(*func);
    else
      genGlobalDecl(static_cast<Decl &>(*item));
  }
}

void IRGenerator::genGlobalDecl(Decl &decl) {
  for (VarDef &def : decl.defs) {
    Symbol *symbol = def.symbol;
    const std::vector<int> dims = arrayDims(def.type);

    // A const scalar is folded at every use and needs no storage.
    if (decl.isConst() && dims.empty())
      continue;

    ir::Constant *init = nullptr;
    ir::Type *type = nullptr;
    if (dims.empty()) {
      type = module_.i32Ty;
      const int32_t value =
          def.hasInit && def.flatInit[0] ? *evalConst(def.flatInit[0]) : 0;
      init = builder_.i32(value);
    } else {
      type = irArrayType(dims);
      size_t cursor = 0;
      if (!def.hasInit)
        init = module_.getZeroInit(type);
      else if (decl.isConst())
        init = buildArrayConstant(dims, symbol->elems, cursor);
      else
        init = buildArrayConstant(dims, *constantValues(def), cursor);
    }
    symbol->ptr = builder_.defineGlobal(def.name, type, init, decl.isConst());
  }
}

// ---------------------------------------------------------------------------
// Functions
// ---------------------------------------------------------------------------

void IRGenerator::genFuncDef(FuncDef &func) {
  FunctionSymbol *symbol = func.symbol;
  currentFunction_ = func.name;

  std::vector<ir::Type *> paramTypes;
  std::vector<std::string> paramNames;
  for (Symbol *param : symbol->params) {
    paramTypes.push_back(irType(param->type));
    paramNames.push_back(param->name + ".arg");
  }
  ir::Function *irFunc = builder_.startFunction(
      irType(func.returnType), paramTypes, func.name, paramNames);
  symbol->func = irFunc;

  // Every parameter gets a stack slot, so that it behaves like a local
  // variable.
  for (size_t i = 0; i < symbol->params.size(); ++i) {
    Symbol *param = symbol->params[i];
    param->ptr = builder_.createAlloca(irType(param->type), param->name);
    builder_.createStore(irFunc->args[i], param->ptr);
  }

  genBlock(*func.body);
  builder_.endFunction();
}

// ---------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------

void IRGenerator::genLocalDecl(Decl &decl) {
  for (VarDef &def : decl.defs) {
    Symbol *symbol = def.symbol;
    const std::vector<int> dims = arrayDims(def.type);

    if (decl.isConst()) {
      if (dims.empty())
        continue;
      // A const array is read-only: it lives in a constant table and is never
      // built at run time.
      symbol->ptr = defineArrayConstant(def, symbol->elems);
      continue;
    }

    symbol->ptr = builder_.createAlloca(irType(def.type), def.name);
    if (!def.hasInit)
      continue;
    if (dims.empty()) {
      Expr *expr = def.flatInit[0];
      builder_.createStore(expr ? genExpr(*expr) : builder_.i32(0),
                           symbol->ptr);
      continue;
    }
    genLocalArrayInit(def);
  }
}

void IRGenerator::genLocalArrayInit(const VarDef &def) {
  ir::Value *base = def.symbol->ptr;
  const size_t count = def.flatInit.size();
  if (count == 0)
    return;
  const int64_t bytes = static_cast<int64_t>(count) * 4;

  if (auto values = constantValues(def)) {
    // Avoid materializing and copying a large, entirely zero table.
    if (std::all_of(values->begin(), values->end(),
                    [](int32_t v) { return v == 0; })) {
      builder_.createMemSet(base, 0, builder_.i32(bytes));
      return;
    }
    ir::GlobalVariable *table = defineArrayConstant(def, *values);
    builder_.createMemCpy(base, table, builder_.i32(bytes));
    return;
  }

  // Otherwise zero the array first, then run the initializers in order.
  const bool complete = std::all_of(def.flatInit.begin(), def.flatInit.end(),
                                    [](Expr *e) { return e; });
  if (!complete)
    builder_.createMemSet(base, 0, builder_.i32(bytes));

  // The flat index of an element has to be split back into one subscript
  // per dimension: element 5 of int[4][2] is e[2][1].
  const std::vector<int> dims = arrayDims(def.type);
  std::vector<ir::Value *> indices{builder_.i32(0)};
  indices.resize(dims.size() + 1);
  for (size_t i = 0; i < count; ++i) {
    if (!def.flatInit[i])
      continue;
    int64_t rest = static_cast<int64_t>(i);
    for (size_t k = dims.size(); k-- > 0;) {
      indices[k + 1] = builder_.i32(rest % dims[k]);
      rest /= dims[k];
    }
    ir::Value *slot = builder_.createGEP(base->type->elem, base, indices);
    builder_.createStore(genExpr(*def.flatInit[i]), slot);
  }
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

void IRGenerator::genBlock(Block &block) {
  for (auto &item : block.items) {
    // Whatever follows a return, break or continue is unreachable.
    if (builder_.insertionBlockTerminated())
      break;
    if (auto *stmt = dynamic_cast<Stmt *>(item.get()))
      genStmt(*stmt);
    else
      genLocalDecl(static_cast<Decl &>(*item));
  }
}

void IRGenerator::genStmt(Stmt &stmt) {
  switch (stmt.kind) {
  case Stmt::Kind::Assign: {
    auto &assign = static_cast<AssignStmt &>(stmt);
    // The address is computed before the value, as the source is read.
    ir::Value *target = genLValAddress(*assign.target);
    ir::Value *value = genExpr(*assign.value);
    builder_.createStore(value, target);
    break;
  }
  case Stmt::Kind::Expr:
    if (auto *expr = static_cast<ExprStmt &>(stmt).expr.get())
      genExpr(*expr);
    break;
  case Stmt::Kind::Block:
    genBlock(*static_cast<BlockStmt &>(stmt).body);
    break;
  case Stmt::Kind::If: {
    auto &ifStmt = static_cast<IfStmt &>(stmt);
    ir::Block *thenBlock = builder_.createBlock("if.then");
    ir::Block *elseBlock =
        ifStmt.elseStmt ? builder_.createBlock("if.else") : nullptr;
    ir::Block *endBlock = builder_.createBlock("if.end");

    genCond(*ifStmt.cond, thenBlock, elseBlock ? elseBlock : endBlock);
    builder_.setInsertPoint(thenBlock);
    genStmt(*ifStmt.thenStmt);
    builder_.branchTo(endBlock);
    if (elseBlock) {
      builder_.setInsertPoint(elseBlock);
      genStmt(*ifStmt.elseStmt);
      builder_.branchTo(endBlock);
    }
    builder_.setInsertPoint(endBlock);
    break;
  }
  case Stmt::Kind::While: {
    auto &whileStmt = static_cast<WhileStmt &>(stmt);
    ir::Block *condBlock = builder_.createBlock("while.cond");
    ir::Block *bodyBlock = builder_.createBlock("while.body");
    ir::Block *endBlock = builder_.createBlock("while.end");

    builder_.createBr(condBlock);
    builder_.setInsertPoint(condBlock);
    genCond(*whileStmt.cond, bodyBlock, endBlock);
    builder_.setInsertPoint(bodyBlock);
    loops_.push_back(Loop{condBlock, endBlock});
    genStmt(*whileStmt.body);
    loops_.pop_back();
    builder_.branchTo(condBlock);
    builder_.setInsertPoint(endBlock);
    break;
  }
  case Stmt::Kind::Break:
    builder_.createBr(loops_.back().end);
    break;
  case Stmt::Kind::Continue:
    builder_.createBr(loops_.back().cond);
    break;
  case Stmt::Kind::Return: {
    auto &ret = static_cast<ReturnStmt &>(stmt);
    builder_.createRet(ret.value ? genExpr(*ret.value) : nullptr);
    break;
  }
  }
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

ir::Value *IRGenerator::genExpr(Expr &expr) {
  // Constant subexpressions are folded wherever they appear.
  if (std::optional<int32_t> value = evalConst(&expr))
    return builder_.i32(*value);

  switch (expr.kind) {
  case Expr::Kind::IntLiteral:
    assert(false && "a literal is always constant");
    return builder_.i32(0);

  case Expr::Kind::VarRef: {
    auto &ref = static_cast<VarRef &>(expr);
    return builder_.createLoad(module_.i32Ty, genLValAddress(ref));
  }

  case Expr::Kind::Unary: {
    auto &unary = static_cast<UnaryExpr &>(expr);
    ir::Value *value = genExpr(*unary.operand);
    switch (unary.op) {
    case Operator::Pos:
      return value;
    case Operator::Neg:
      return builder_.createBinOp(ir::Opcode::Sub, builder_.i32(0), value);
    case Operator::Not:
      return builder_.createCast(
          ir::Opcode::ZExt,
          builder_.createICmp(ir::CmpPred::EQ, value, builder_.i32(0)),
          module_.i32Ty);
    default:
      assert(false && "not a unary operator");
      return value;
    }
  }

  case Expr::Kind::Binary: {
    auto &binary = static_cast<BinaryExpr &>(expr);
    if (binary.op == Operator::And || binary.op == Operator::Or) {
      // Used as a value, a short-circuit condition computes 0 or 1 into a
      // temporary slot.
      ir::Instruction *slot = builder_.createAlloca(module_.i32Ty);
      ir::Block *ifTrue = builder_.createBlock(
          binary.op == Operator::And ? "land.true" : "lor.true");
      ir::Block *ifFalse = builder_.createBlock(
          binary.op == Operator::And ? "land.false" : "lor.false");
      ir::Block *endBlock = builder_.createBlock(
          binary.op == Operator::And ? "land.end" : "lor.end");
      genCond(expr, ifTrue, ifFalse);

      builder_.setInsertPoint(ifTrue);
      builder_.createStore(builder_.i32(1), slot);
      builder_.createBr(endBlock);
      builder_.setInsertPoint(ifFalse);
      builder_.createStore(builder_.i32(0), slot);
      builder_.createBr(endBlock);
      builder_.setInsertPoint(endBlock);
      return builder_.createLoad(module_.i32Ty, slot);
    }

    ir::Value *lhs = genExpr(*binary.lhs);
    ir::Value *rhs = genExpr(*binary.rhs);
    switch (binary.op) {
    case Operator::Add:
      return builder_.createBinOp(ir::Opcode::Add, lhs, rhs);
    case Operator::Sub:
      return builder_.createBinOp(ir::Opcode::Sub, lhs, rhs);
    case Operator::Mul:
      return builder_.createBinOp(ir::Opcode::Mul, lhs, rhs);
    case Operator::Div:
      return builder_.createBinOp(ir::Opcode::SDiv, lhs, rhs);
    case Operator::Rem:
      return builder_.createBinOp(ir::Opcode::SRem, lhs, rhs);
    case Operator::Lt:
    case Operator::Gt:
    case Operator::Le:
    case Operator::Ge:
    case Operator::Eq:
    case Operator::Ne: {
      ir::CmpPred pred;
      switch (binary.op) {
      case Operator::Lt:
        pred = ir::CmpPred::SLT;
        break;
      case Operator::Gt:
        pred = ir::CmpPred::SGT;
        break;
      case Operator::Le:
        pred = ir::CmpPred::SLE;
        break;
      case Operator::Ge:
        pred = ir::CmpPred::SGE;
        break;
      case Operator::Eq:
        pred = ir::CmpPred::EQ;
        break;
      default:
        pred = ir::CmpPred::NE;
        break;
      }
      return builder_.createCast(
          ir::Opcode::ZExt, builder_.createICmp(pred, lhs, rhs), module_.i32Ty);
    }
    default:
      assert(false && "not a binary operator");
      return lhs;
    }
  }

  case Expr::Kind::Call:
    return genCall(static_cast<CallExpr &>(expr));
  }
  assert(false);
  return builder_.i32(0);
}

void IRGenerator::genCond(Expr &cond, ir::Block *ifTrue, ir::Block *ifFalse) {
  switch (cond.kind) {
  case Expr::Kind::Binary: {
    auto &binary = static_cast<BinaryExpr &>(cond);
    switch (binary.op) {
    case Operator::And: {
      // Both sides must hold: the left side decides between "evaluate the
      // right side" and "false".
      ir::Block *rhsBlock = builder_.createBlock("land.rhs");
      genCond(*binary.lhs, rhsBlock, ifFalse);
      builder_.setInsertPoint(rhsBlock);
      genCond(*binary.rhs, ifTrue, ifFalse);
      return;
    }
    case Operator::Or: {
      ir::Block *rhsBlock = builder_.createBlock("lor.rhs");
      genCond(*binary.lhs, ifTrue, rhsBlock);
      builder_.setInsertPoint(rhsBlock);
      genCond(*binary.rhs, ifTrue, ifFalse);
      return;
    }
    default:
      break;
    }
    break;
  }
  case Expr::Kind::Unary: {
    auto &unary = static_cast<UnaryExpr &>(cond);
    if (unary.op == Operator::Not) {
      // !x swaps the two outcomes.
      genCond(*unary.operand, ifFalse, ifTrue);
      return;
    }
    break;
  }
  default:
    break;
  }

  // Anything else: evaluate it and test against zero.
  ir::Value *value = genExpr(cond);
  ir::Value *test =
      builder_.createICmp(ir::CmpPred::NE, value, builder_.i32(0));
  builder_.createCondBr(test, ifTrue, ifFalse);
}

ir::Value *IRGenerator::genLValAddress(VarRef &ref) {
  const std::vector<int> dims = indexDims(ref.symbol->type);
  const size_t count = std::min(ref.indices.size(), dims.size());

  if (ref.symbol->type->isPointer()) {
    // An array parameter lives in a slot that holds the caller's pointer, so
    // the pointer itself has to be loaded before it can be subscripted.  The
    // pointee is the first row: the first subscript steps whole rows and
    // every later subscript walks into the row.
    ir::Type *rowType = irType(ref.symbol->type->elem);
    ir::Value *base =
        builder_.createLoad(module_.pointerTo(rowType), ref.symbol->ptr);
    if (count == 0)
      return base;
    std::vector<ir::Value *> indices;
    for (size_t k = 0; k < count; ++k)
      indices.push_back(genExpr(*ref.indices[k]));
    return builder_.createGEP(rowType, base, std::move(indices));
  }

  ir::Value *base = ref.symbol->ptr;
  if (count == 0)
    return base;
  // For an array variable the leading index steps into the array itself and
  // the subscripts then walk dimension by dimension.
  ir::Type *srcTy = irType(ref.symbol->type);
  std::vector<ir::Value *> indices{builder_.i32(0)};
  for (size_t k = 0; k < count; ++k)
    indices.push_back(genExpr(*ref.indices[k]));
  return builder_.createGEP(srcTy, base, std::move(indices));
}

ir::Value *IRGenerator::genCall(CallExpr &call) {
  FunctionSymbol *fn = call.symbol;

  // The timer functions are macros in the C runtime: they call the runtime
  // entry with the line number of the call.  The declaration is only made
  // when a program actually times something.
  if (fn->name == "starttime" || fn->name == "stoptime") {
    ir::Function *timer = builder_.getOrDeclareFunction(
        "_sysy_" + fn->name, module_.voidTy, {module_.i32Ty});
    return builder_.createCall(timer, {builder_.i32(call.line)});
  }

  ir::Function *callee = fn->func;

  // Arguments are evaluated from left to right.  An array argument passes the
  // address of the array, bitcast to the pointer type the callee declares:
  // "int f(int x[][2])" called with "a" of type int[32][2] sees the same
  // address under a different type.
  std::vector<ir::Value *> args;
  for (size_t i = 0; i < call.args.size(); ++i) {
    Expr &arg = *call.args[i];
    const bool isArray =
        i < fn->type->params.size() && fn->type->params[i]->isPointer();
    ir::Value *value;
    if (isArray)
      value = genLValAddress(static_cast<VarRef &>(arg));
    else
      value = genExpr(arg);
    if (isArray && value->type != callee->type->params[i])
      value = builder_.createCast(ir::Opcode::BitCast, value,
                                  callee->type->params[i]);
    args.push_back(value);
  }
  return builder_.createCall(callee, args);
}

} // namespace sysy
