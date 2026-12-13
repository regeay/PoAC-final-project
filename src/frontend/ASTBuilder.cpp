#include "frontend/ASTBuilder.h"

#include <antlr4-runtime.h>
#include <utility>

#include "SysYParser.h"

namespace sysy {

namespace {

using antlr4::tree::TerminalNode;

// The visitor returns nodes as raw pointers inside std::any (which cannot
// hold a unique_ptr); the parent adopts each one as soon as it gets it.
template <typename T>
T *node(const std::any &value) {
  return std::any_cast<T *>(value);
}

template <typename T>
std::unique_ptr<T> adopt(const std::any &value) {
  return std::unique_ptr<T>(node<T>(value));
}

int lineOf(antlr4::ParserRuleContext *ctx) {
  return static_cast<int>(ctx->getStart()->getLine());
}

int lineOf(TerminalNode *terminal) {
  return static_cast<int>(terminal->getSymbol()->getLine());
}

BinaryExpr *makeBinary(Operator op, Expr *lhs, Expr *rhs, int line) {
  auto *expr = new BinaryExpr;
  expr->line = line;
  expr->op = op;
  expr->lhs = std::unique_ptr<Expr>(lhs);
  expr->rhs = std::unique_ptr<Expr>(rhs);
  return expr;
}

// Builds the left-associative tree of a left-recursive rule such as
// addExp: mulExp | addExp ('+' | '-') mulExp.
//
// ANTLR nests such a rule so that the outermost context holds the last
// operator; the chain is walked from the outside in and the tree is rebuilt
// from the inside out, which keeps long chains such as "a + b + c + ..."
// from recursing once per term.
template <typename Ctx, typename OperandCtx>
Expr *
buildChain(ASTBuilder &builder, Ctx *ctx, OperandCtx *(Ctx::*operand)(),
           Ctx *(Ctx::*recursive)(),
           std::initializer_list<std::pair<TerminalNode *(Ctx::*)(), Operator>>
               operators) {
  std::vector<std::pair<Operator, OperandCtx *>> pending;
  Ctx *cur = ctx;
  while ((cur->*recursive)()) {
    Operator op = Operator::Add;
    for (const auto &entry : operators)
      if ((cur->*(entry.first))())
        op = entry.second;
    pending.emplace_back(op, (cur->*operand)());
    cur = (cur->*recursive)();
  }

  Expr *result = node<Expr>(builder.visit((cur->*operand)()));
  for (auto it = pending.rbegin(); it != pending.rend(); ++it)
    result = makeBinary(it->first, result,
                        node<Expr>(builder.visit(it->second)), lineOf(ctx));
  return result;
}

} // namespace

std::unique_ptr<CompUnit> ASTBuilder::build(SysYParser::CompUnitContext *ctx) {
  auto unit = std::make_unique<CompUnit>();
  // decl() and funcDef() lose the source order, so walk the children.
  for (auto *child : ctx->children) {
    auto *rule = dynamic_cast<antlr4::ParserRuleContext *>(child);
    if (!rule)
      continue;
    if (dynamic_cast<SysYParser::FuncDefContext *>(rule))
      unit->items.push_back(adopt<FuncDef>(visit(rule)));
    else
      unit->items.push_back(adopt<Decl>(visit(rule)));
  }
  return unit;
}

// ---------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------

std::unique_ptr<InitVal>
ASTBuilder::buildInit(SysYParser::InitValContext *ctx) {
  if (!ctx)
    return nullptr;
  return adopt<InitVal>(visit(ctx));
}

std::unique_ptr<InitVal>
ASTBuilder::buildConstInit(SysYParser::ConstInitValContext *ctx) {
  return adopt<InitVal>(visit(ctx));
}

void ASTBuilder::fillVarDef(
    VarDef &def, TerminalNode *ident,
    const std::vector<SysYParser::ConstExpContext *> &dims, bool hasInit) {
  def.line = lineOf(ident);
  def.hasInit = hasInit;
  for (auto *dim : dims)
    def.dims.push_back(adopt<Expr>(visit(dim)));
}

std::any ASTBuilder::visitDecl(SysYParser::DeclContext *ctx) {
  return ctx->constDecl() ? visit(ctx->constDecl()) : visit(ctx->varDecl());
}

std::any ASTBuilder::visitConstDecl(SysYParser::ConstDeclContext *ctx) {
  auto *decl = new Decl(true);
  decl->line = lineOf(ctx);
  for (auto *var : ctx->constDef()) {
    VarDef def;
    def.name = var->IDENT()->getText();
    fillVarDef(def, var->IDENT(), var->constExp(), var->ASSIGN() != nullptr);
    def.init = buildConstInit(var->constInitVal());
    decl->defs.push_back(std::move(def));
  }
  return decl;
}

std::any ASTBuilder::visitVarDecl(SysYParser::VarDeclContext *ctx) {
  auto *decl = new Decl(false);
  decl->line = lineOf(ctx);
  for (auto *var : ctx->varDef()) {
    VarDef def;
    def.name = var->IDENT()->getText();
    fillVarDef(def, var->IDENT(), var->constExp(), var->ASSIGN() != nullptr);
    def.init = buildInit(var->initVal());
    decl->defs.push_back(std::move(def));
  }
  return decl;
}

std::any ASTBuilder::visitConstInitExp(SysYParser::ConstInitExpContext *ctx) {
  auto *init = new InitVal;
  init->line = lineOf(ctx);
  init->expr = adopt<Expr>(visit(ctx->constExp()));
  return init;
}

std::any ASTBuilder::visitConstInitList(SysYParser::ConstInitListContext *ctx) {
  auto *init = new InitVal;
  init->line = lineOf(ctx);
  init->isList = true;
  for (auto *item : ctx->constInitVal())
    init->items.push_back(buildConstInit(item));
  return init;
}

std::any ASTBuilder::visitInitExp(SysYParser::InitExpContext *ctx) {
  auto *init = new InitVal;
  init->line = lineOf(ctx);
  init->expr = adopt<Expr>(visit(ctx->exp()));
  return init;
}

std::any ASTBuilder::visitInitList(SysYParser::InitListContext *ctx) {
  auto *init = new InitVal;
  init->line = lineOf(ctx);
  init->isList = true;
  for (auto *item : ctx->initVal())
    init->items.push_back(buildInit(item));
  return init;
}

std::any ASTBuilder::visitFuncDef(SysYParser::FuncDefContext *ctx) {
  auto *func = new FuncDef;
  func->line = lineOf(ctx);
  func->name = ctx->IDENT()->getText();
  func->returnsInt = ctx->funcType()->INT() != nullptr;
  if (ctx->funcFParams())
    for (auto *param : ctx->funcFParams()->funcFParam()) {
      Param p;
      p.line = lineOf(param->IDENT());
      p.name = param->IDENT()->getText();
      p.isArray = !param->L_BRACKT().empty();
      for (auto *dim : param->exp())
        p.dims.push_back(adopt<Expr>(visit(dim)));
      func->params.push_back(std::move(p));
    }
  func->body = adopt<Block>(visit(ctx->block()));
  return func;
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

std::any ASTBuilder::visitBlock(SysYParser::BlockContext *ctx) {
  auto *block = new Block;
  for (auto *item : ctx->blockItem())
    block->items.push_back(adopt<Node>(visit(item)));
  return block;
}

std::any ASTBuilder::visitBlockItem(SysYParser::BlockItemContext *ctx) {
  if (ctx->decl())
    return static_cast<Node *>(adopt<Decl>(visit(ctx->decl())).release());
  return static_cast<Node *>(adopt<Stmt>(visit(ctx->stmt())).release());
}

std::any ASTBuilder::visitAssignStmt(SysYParser::AssignStmtContext *ctx) {
  auto *stmt = new AssignStmt;
  stmt->line = lineOf(ctx);
  stmt->target = adopt<VarRef>(visit(ctx->lVal()));
  stmt->value = adopt<Expr>(visit(ctx->exp()));
  return static_cast<Stmt *>(stmt);
}

std::any ASTBuilder::visitExprStmt(SysYParser::ExprStmtContext *ctx) {
  auto *stmt = new ExprStmt;
  stmt->line = lineOf(ctx);
  if (ctx->exp())
    stmt->expr = adopt<Expr>(visit(ctx->exp()));
  return static_cast<Stmt *>(stmt);
}

std::any ASTBuilder::visitBlockStmt(SysYParser::BlockStmtContext *ctx) {
  auto *stmt = new BlockStmt;
  stmt->line = lineOf(ctx);
  stmt->body = adopt<Block>(visit(ctx->block()));
  return static_cast<Stmt *>(stmt);
}

std::any ASTBuilder::visitIfStmt(SysYParser::IfStmtContext *ctx) {
  auto *stmt = new IfStmt;
  stmt->line = lineOf(ctx);
  stmt->cond = adopt<Expr>(visit(ctx->cond()));
  auto stmts = ctx->stmt();
  stmt->thenStmt = adopt<Stmt>(visit(stmts[0]));
  if (stmts.size() > 1)
    stmt->elseStmt = adopt<Stmt>(visit(stmts[1]));
  return static_cast<Stmt *>(stmt);
}

std::any ASTBuilder::visitWhileStmt(SysYParser::WhileStmtContext *ctx) {
  auto *stmt = new WhileStmt;
  stmt->line = lineOf(ctx);
  stmt->cond = adopt<Expr>(visit(ctx->cond()));
  stmt->body = adopt<Stmt>(visit(ctx->stmt()));
  return static_cast<Stmt *>(stmt);
}

std::any ASTBuilder::visitBreakStmt(SysYParser::BreakStmtContext *ctx) {
  auto *stmt = new BreakStmt;
  stmt->line = lineOf(ctx);
  return static_cast<Stmt *>(stmt);
}

std::any ASTBuilder::visitContinueStmt(SysYParser::ContinueStmtContext *ctx) {
  auto *stmt = new ContinueStmt;
  stmt->line = lineOf(ctx);
  return static_cast<Stmt *>(stmt);
}

std::any ASTBuilder::visitReturnStmt(SysYParser::ReturnStmtContext *ctx) {
  auto *stmt = new ReturnStmt;
  stmt->line = lineOf(ctx);
  if (ctx->exp())
    stmt->value = adopt<Expr>(visit(ctx->exp()));
  return static_cast<Stmt *>(stmt);
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

std::any ASTBuilder::visitExp(SysYParser::ExpContext *ctx) {
  return visit(ctx->addExp());
}

std::any ASTBuilder::visitCond(SysYParser::CondContext *ctx) {
  return visit(ctx->lOrExp());
}

std::any ASTBuilder::visitConstExp(SysYParser::ConstExpContext *ctx) {
  return visit(ctx->addExp());
}

std::any ASTBuilder::visitLVal(SysYParser::LValContext *ctx) {
  auto *ref = new VarRef;
  ref->line = lineOf(ctx);
  ref->name = ctx->IDENT()->getText();
  for (auto *index : ctx->exp())
    ref->indices.push_back(adopt<Expr>(visit(index)));
  return ref;
}

std::any ASTBuilder::visitParenExp(SysYParser::ParenExpContext *ctx) {
  return visit(ctx->exp());
}

std::any ASTBuilder::visitLvalExp(SysYParser::LvalExpContext *ctx) {
  return static_cast<Expr *>(adopt<VarRef>(visit(ctx->lVal())).release());
}

std::any ASTBuilder::visitNumberExp(SysYParser::NumberExpContext *ctx) {
  return visit(ctx->number());
}

std::any ASTBuilder::visitNumber(SysYParser::NumberContext *ctx) {
  auto *literal = new IntLiteral;
  literal->line = lineOf(ctx);
  // A leading 0x / 0X makes the constant hexadecimal, a bare leading 0 makes
  // it octal, anything else is decimal.  The unsigned arithmetic wraps around
  // for literals wider than 64 bits, and the result is truncated to 32 bits.
  const std::string text = ctx->INTEGER_CONST()->getText();
  uint64_t value = 0;
  size_t pos = 0;
  unsigned base = 10;
  if (text.size() > 1 && text[0] == '0') {
    if (text[1] == 'x' || text[1] == 'X') {
      base = 16;
      pos = 2;
    } else {
      base = 8;
    }
  }
  for (; pos < text.size(); ++pos) {
    unsigned char c = static_cast<unsigned char>(text[pos]);
    unsigned digit = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
    value = value * base + digit;
  }
  literal->value = static_cast<int32_t>(static_cast<uint32_t>(value));
  return static_cast<Expr *>(literal);
}

std::any ASTBuilder::visitPrimaryUnary(SysYParser::PrimaryUnaryContext *ctx) {
  return visit(ctx->primaryExp());
}

std::any ASTBuilder::visitCallUnary(SysYParser::CallUnaryContext *ctx) {
  auto *call = new CallExpr;
  call->line = lineOf(ctx);
  call->callee = ctx->IDENT()->getText();
  if (ctx->funcRParams())
    for (auto *arg : ctx->funcRParams()->exp())
      call->args.push_back(adopt<Expr>(visit(arg)));
  return static_cast<Expr *>(call);
}

std::any ASTBuilder::visitUnaryUnary(SysYParser::UnaryUnaryContext *ctx) {
  auto *expr = new UnaryExpr;
  expr->line = lineOf(ctx);
  auto *op = ctx->unaryOp();
  if (op->PLUS())
    expr->op = Operator::Pos;
  else if (op->MINUS())
    expr->op = Operator::Neg;
  else
    expr->op = Operator::Not;
  expr->operand = adopt<Expr>(visit(ctx->unaryExp()));
  return static_cast<Expr *>(expr);
}

std::any ASTBuilder::visitMulExp(SysYParser::MulExpContext *ctx) {
  using Ctx = SysYParser::MulExpContext;
  return buildChain(*this, ctx, &Ctx::unaryExp, &Ctx::mulExp,
                    {{&Ctx::MUL, Operator::Mul},
                     {&Ctx::DIV, Operator::Div},
                     {&Ctx::MOD, Operator::Rem}});
}

std::any ASTBuilder::visitAddExp(SysYParser::AddExpContext *ctx) {
  using Ctx = SysYParser::AddExpContext;
  return buildChain(
      *this, ctx, &Ctx::mulExp, &Ctx::addExp,
      {{&Ctx::PLUS, Operator::Add}, {&Ctx::MINUS, Operator::Sub}});
}

std::any ASTBuilder::visitRelExp(SysYParser::RelExpContext *ctx) {
  using Ctx = SysYParser::RelExpContext;
  return buildChain(*this, ctx, &Ctx::addExp, &Ctx::relExp,
                    {{&Ctx::LT, Operator::Lt},
                     {&Ctx::GT, Operator::Gt},
                     {&Ctx::LE, Operator::Le},
                     {&Ctx::GE, Operator::Ge}});
}

std::any ASTBuilder::visitEqExp(SysYParser::EqExpContext *ctx) {
  using Ctx = SysYParser::EqExpContext;
  return buildChain(*this, ctx, &Ctx::relExp, &Ctx::eqExp,
                    {{&Ctx::EQ, Operator::Eq}, {&Ctx::NEQ, Operator::Ne}});
}

std::any ASTBuilder::visitLAndExp(SysYParser::LAndExpContext *ctx) {
  using Ctx = SysYParser::LAndExpContext;
  return buildChain(*this, ctx, &Ctx::eqExp, &Ctx::lAndExp,
                    {{&Ctx::AND, Operator::And}});
}

std::any ASTBuilder::visitLOrExp(SysYParser::LOrExpContext *ctx) {
  using Ctx = SysYParser::LOrExpContext;
  return buildChain(*this, ctx, &Ctx::lAndExp, &Ctx::lOrExp,
                    {{&Ctx::OR, Operator::Or}});
}

} // namespace sysy
