#include "frontend/SemanticAnalyzer.h"

#include "frontend/ConstEval.h"

namespace sysy {

SemanticAnalyzer::SemanticAnalyzer(TypeTable &types, Diagnostics &diagnostics)
    : types(types), diag(diagnostics) {
  declareBuiltins();
}

// The integer subset of the SysY runtime library.
void SemanticAnalyzer::declareBuiltins() {
  Type *intArray = types.pointer(types.intTy);
  struct Builtin {
    const char *name;
    Type *ret;
    std::vector<Type *> params;
  };
  const Builtin builtins[] = {
      {"getint", types.intTy, {}},
      {"getch", types.intTy, {}},
      {"getarray", types.intTy, {intArray}},
      {"putint", types.voidTy, {types.intTy}},
      {"putch", types.voidTy, {types.intTy}},
      {"putarray", types.voidTy, {types.intTy, intArray}},
      // The timer functions of the SysY runtime: they report to stderr only.
      {"starttime", types.voidTy, {}},
      {"stoptime", types.voidTy, {}},
  };
  for (const Builtin &builtin : builtins)
    symbols.declareFunction(
        builtin.name, types.function(builtin.ret, builtin.params), true, 0);
}

SymbolTable &SemanticAnalyzer::analyze(CompUnit &unit) {
  for (auto &item : unit.items) {
    if (auto *func = dynamic_cast<FuncDef *>(item.get()))
      checkFuncDef(*func);
    else
      checkDecl(static_cast<Decl &>(*item));
  }
  if (!symbols.lookupFunction("main"))
    diag.error(1, 1, "no 'main' function defined");
  return symbols;
}

// ---------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------

int SemanticAnalyzer::checkDimension(Expr &expr) {
  checkExpr(expr);
  requireInt(expr, "array dimension");
  std::optional<int32_t> value = evalConst(&expr);
  if (!value) {
    diag.error(expr.line, 1, "array dimension is not a constant expression");
    return 1;
  }
  if (*value < 0) {
    diag.error(expr.line, 1, "array dimension is negative");
    return 1;
  }
  return *value;
}

void SemanticAnalyzer::flattenInit(const Type *type, InitVal &init,
                                   int64_t base, std::vector<Expr *> &out) {
  if (type->isInt()) {
    // A scalar is initialized by an expression, or by braces around it.
    // Empty braces ("int a = {}") leave it at zero.
    if (init.isList) {
      if (init.items.size() > 1)
        diag.error(init.line, 1, "too many initializers for a scalar");
      for (auto &item : init.items)
        flattenInit(type, *item, base, out);
      return;
    }
    checkExpr(*init.expr);
    requireInt(*init.expr, "initializer");
    out[static_cast<size_t>(base)] = init.expr.get();
    return;
  }

  if (!init.isList) {
    diag.error(init.line, 1, "array initializer must be a brace-enclosed list");
    return;
  }

  const Type *elem = type->elem;
  const int64_t slots = type->count;
  const int64_t size = elem->elementCount(); // int elements per sub-object
  int64_t slot = 0;                          // next sub-object of this array
  size_t i = 0;                              // next initializer item
  while (i < init.items.size()) {
    InitVal &item = *init.items[i];
    if (slot >= slots) {
      diag.error(item.line, 1,
                 "too many initializers for '" + typeName(type) + "'");
      return;
    }
    if (item.isList) {
      // A braced item initializes the next sub-object completely.
      flattenInit(elem, item, base + slot * size, out);
      ++slot;
      ++i;
      continue;
    }
    if (elem->isInt()) {
      flattenInit(elem, item, base + slot * size, out);
      ++slot;
      ++i;
      continue;
    }
    // A scalar item after an array item fills the next int element in
    // row-major order, until the sub-object is full or a brace appears.
    int64_t k = 0;
    while (i < init.items.size() && !init.items[i]->isList && k < size) {
      flattenInit(types.intTy, *init.items[i], base + slot * size + k, out);
      ++i;
      ++k;
    }
    ++slot;
  }
}

void SemanticAnalyzer::checkDecl(Decl &decl) {
  const bool isGlobal = symbols.currentScope() == symbols.globalScope();

  for (VarDef &def : decl.defs) {
    std::vector<int> dims;
    for (auto &dim : def.dims)
      dims.push_back(checkDimension(*dim));
    def.type = dims.empty() ? types.intTy : types.arrayWithDims(dims);

    int64_t count = def.type->elementCount();
    if (count < 0 || count > (int64_t(1) << 31)) {
      diag.error(def.line, 1, "array '" + def.name + "' is too large");
      count = 1;
      def.type = types.intTy;
    }

    // At the top level a name may be used only once, functions included.
    bool taken = false;
    if (isGlobal && symbols.lookupFunction(def.name)) {
      diag.error(def.line, 1,
                 "redefinition of '" + def.name + "' as a different symbol");
      taken = true;
    }
    auto [symbol, created] =
        symbols.declareVariable(def.name, def.type, decl.isConst(), def.line);
    if (!created && !taken)
      diag.error(def.line, 1,
                 "redefinition of '" + def.name + "' (first defined on line " +
                     std::to_string(symbol->line) + ")");
    def.symbol = symbol;

    if (decl.isConst() && !def.hasInit)
      diag.error(def.line, 1,
                 "const variable '" + def.name + "' must be initialized");

    // Flatten the initializer into one expression per int element.
    def.flatInit.clear();
    if (def.hasInit) {
      def.flatInit.assign(static_cast<size_t>(count), nullptr);
      flattenInit(def.type, *def.init, 0, def.flatInit);
    }

    if (!created)
      continue;
    if (decl.isConst()) {
      // Every element of a const variable is known at compile time.
      std::vector<int32_t> values(static_cast<size_t>(count), 0);
      for (size_t i = 0; i < def.flatInit.size(); ++i) {
        Expr *expr = def.flatInit[i];
        if (!expr)
          continue;
        std::optional<int32_t> value = evalConst(expr);
        if (!value)
          diag.error(expr->line, 1,
                     "initializer of const variable '" + def.name +
                         "' is not a constant expression");
        else
          values[i] = *value;
      }
      if (dims.empty()) {
        symbol->hasValue = true;
        symbol->value = values.empty() ? 0 : values[0];
      } else {
        symbol->elems = std::move(values);
      }
    } else if (isGlobal) {
      for (Expr *expr : def.flatInit)
        if (expr && !evalConst(expr))
          diag.error(expr->line, 1,
                     "initializer of global variable '" + def.name +
                         "' is not a constant expression");
    }
  }
}

// ---------------------------------------------------------------------------
// Functions
// ---------------------------------------------------------------------------

void SemanticAnalyzer::checkFuncDef(FuncDef &func) {
  func.returnType = func.returnsInt ? types.intTy : types.voidTy;

  // Parameters live in the same scope as the outermost block of the body.
  std::vector<Type *> paramTypes;
  std::vector<Symbol *> paramSymbols;
  symbols.pushScope();
  for (Param &param : func.params) {
    Type *type = types.intTy;
    if (param.isArray) {
      std::vector<int> dims;
      for (auto &dim : param.dims)
        dims.push_back(checkDimension(*dim));
      type =
          types.pointer(dims.empty() ? types.intTy : types.arrayWithDims(dims));
    }
    auto [symbol, created] =
        symbols.declareVariable(param.name, type, false, param.line);
    if (!created)
      diag.error(param.line, 1,
                 "redefinition of parameter '" + param.name + "'");
    else
      symbol->isParam = true;
    paramTypes.push_back(type);
    paramSymbols.push_back(symbol);
  }

  Type *funcType = types.function(func.returnType, paramTypes);
  bool taken = false;
  if (symbols.globalVariable(func.name)) {
    diag.error(func.line, 1,
               "redefinition of '" + func.name + "' as a different symbol");
    taken = true;
  }
  auto [symbol, created] =
      symbols.declareFunction(func.name, funcType, false, func.line);
  if (!created && !taken) {
    diag.error(func.line, 1,
               symbol->isBuiltin
                   ? "redefinition of library function '" + func.name + "'"
                   : "redefinition of function '" + func.name + "'");
  } else if (created) {
    symbol->params = std::move(paramSymbols);
  }
  if (func.name == "main" && (!func.returnsInt || !func.params.empty()))
    diag.error(func.line, 1, "'main' must take no parameters and return int");

  func.symbol = symbol;
  currentFunction = symbol;
  loopDepth = 0;
  checkBlockItems(*func.body);
  currentFunction = nullptr;
  symbols.popScope();
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

void SemanticAnalyzer::checkBlockItems(Block &block) {
  for (auto &item : block.items) {
    if (auto *stmt = dynamic_cast<Stmt *>(item.get()))
      checkStmt(*stmt);
    else
      checkDecl(static_cast<Decl &>(*item));
  }
}

void SemanticAnalyzer::checkStmt(Stmt &stmt) {
  switch (stmt.kind) {
  case Stmt::Kind::Assign: {
    auto &assign = static_cast<AssignStmt &>(stmt);
    checkVarRef(*assign.target);
    if (assign.target->symbol) {
      if (assign.target->symbol->isConst)
        diag.error(stmt.line, 1,
                   "assignment of read-only variable '" + assign.target->name +
                       "'");
      else if (!assign.target->type->isInt())
        diag.error(stmt.line, 1, "cannot assign to an array");
    }
    checkExpr(*assign.value);
    requireInt(*assign.value, "assigned value");
    break;
  }
  case Stmt::Kind::Expr:
    if (auto *expr = static_cast<ExprStmt &>(stmt).expr.get())
      checkExpr(*expr);
    break;
  case Stmt::Kind::Block: {
    symbols.pushScope();
    checkBlockItems(*static_cast<BlockStmt &>(stmt).body);
    symbols.popScope();
    break;
  }
  case Stmt::Kind::If: {
    auto &ifStmt = static_cast<IfStmt &>(stmt);
    checkExpr(*ifStmt.cond);
    requireInt(*ifStmt.cond, "condition");
    checkStmt(*ifStmt.thenStmt);
    if (ifStmt.elseStmt)
      checkStmt(*ifStmt.elseStmt);
    break;
  }
  case Stmt::Kind::While: {
    auto &whileStmt = static_cast<WhileStmt &>(stmt);
    checkExpr(*whileStmt.cond);
    requireInt(*whileStmt.cond, "condition");
    ++loopDepth;
    checkStmt(*whileStmt.body);
    --loopDepth;
    break;
  }
  case Stmt::Kind::Break:
    if (loopDepth == 0)
      diag.error(stmt.line, 1, "'break' statement not in a loop");
    break;
  case Stmt::Kind::Continue:
    if (loopDepth == 0)
      diag.error(stmt.line, 1, "'continue' statement not in a loop");
    break;
  case Stmt::Kind::Return: {
    auto &ret = static_cast<ReturnStmt &>(stmt);
    const bool returnsVoid =
        currentFunction && currentFunction->type->ret->isVoid();
    if (ret.value) {
      checkExpr(*ret.value);
      requireInt(*ret.value, "return value");
      if (returnsVoid)
        diag.error(stmt.line, 1,
                   "void function '" + currentFunction->name +
                       "' must not return a value");
    } else if (currentFunction && !returnsVoid) {
      diag.error(stmt.line, 1,
                 "non-void function '" + currentFunction->name +
                     "' must return a value");
    }
    break;
  }
  }
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

void SemanticAnalyzer::requireInt(Expr &expr, const std::string &role) {
  if (expr.type->isInt())
    return;
  if (expr.type->isVoid())
    diag.error(expr.line, 1, "void function call used as " + role);
  else
    diag.error(expr.line, 1, "array used as " + role);
  expr.type = types.intTy; // keep going
}

void SemanticAnalyzer::checkVarRef(VarRef &ref) {
  for (auto &index : ref.indices) {
    checkExpr(*index);
    requireInt(*index, "array subscript");
  }

  ref.symbol = symbols.lookupVariable(ref.name);
  if (!ref.symbol) {
    diag.error(ref.line, 1, "use of undeclared identifier '" + ref.name + "'");
    ref.type = types.intTy;
    return;
  }

  const std::vector<int> dims = indexDims(ref.symbol->type);
  if (ref.indices.size() > dims.size())
    diag.error(ref.line, 1, "too many subscripts for '" + ref.name + "'");
  Type *type = ref.symbol->type;
  for (size_t i = 0; i < std::min(ref.indices.size(), dims.size()); ++i)
    type = indexedType(type);
  ref.type = type;
}

void SemanticAnalyzer::checkCall(CallExpr &call) {
  FunctionSymbol *fn = symbols.lookupFunction(call.callee);
  if (!fn) {
    if (symbols.lookupVariable(call.callee))
      diag.error(call.line, 1,
                 "called object '" + call.callee + "' is not a function");
    else
      diag.error(call.line, 1,
                 "use of undeclared function '" + call.callee + "'");
  }
  for (auto &arg : call.args)
    checkExpr(*arg);
  if (!fn) {
    call.type = types.intTy;
    return;
  }
  call.symbol = fn;

  const size_t want = fn->type->params.size();
  const size_t got = call.args.size();
  if (want != got)
    diag.error(call.line, 1,
               got < want ? "too few arguments in call to '" + call.callee +
                                "': expected " + std::to_string(want) +
                                ", got " + std::to_string(got)
                          : "too many arguments in call to '" + call.callee +
                                "': expected " + std::to_string(want) +
                                ", got " + std::to_string(got));

  for (size_t i = 0; i < got && i < want; ++i) {
    Expr &arg = *call.args[i];
    Type *param = fn->type->params[i];
    if (!param->isPointer()) {
      requireInt(arg, "argument " + std::to_string(i + 1));
      continue;
    }
    // An array parameter accepts an array (or part of one) whose remaining
    // dimensions match the parameter's.
    const bool isArray = arg.type->isArray() || arg.type->isPointer();
    if (!isArray || arg.type->elem != param->elem)
      diag.error(arg.line, 1,
                 "argument " + std::to_string(i + 1) + " to '" + call.callee +
                     "' has type " + typeName(arg.type) + ", expected " +
                     typeName(param));
  }
  call.type = fn->type->ret;
}

void SemanticAnalyzer::checkExpr(Expr &expr) {
  switch (expr.kind) {
  case Expr::Kind::IntLiteral:
    expr.type = types.intTy;
    return;
  case Expr::Kind::VarRef:
    checkVarRef(static_cast<VarRef &>(expr));
    return;
  case Expr::Kind::Unary: {
    auto &unary = static_cast<UnaryExpr &>(expr);
    checkExpr(*unary.operand);
    requireInt(*unary.operand,
               std::string("operand of '") + operatorName(unary.op) + "'");
    expr.type = types.intTy;
    return;
  }
  case Expr::Kind::Binary: {
    auto &binary = static_cast<BinaryExpr &>(expr);
    checkExpr(*binary.lhs);
    requireInt(*binary.lhs, std::string("left operand of '") +
                                operatorName(binary.op) + "'");
    checkExpr(*binary.rhs);
    requireInt(*binary.rhs, std::string("right operand of '") +
                                operatorName(binary.op) + "'");
    expr.type = types.intTy;
    return;
  }
  case Expr::Kind::Call:
    checkCall(static_cast<CallExpr &>(expr));
    return;
  }
}

} // namespace sysy
