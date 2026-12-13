// Turns the ANTLR parse tree into the SysY AST.

#pragma once

#include <any>
#include <memory>
#include <vector>

#include "SysYParserBaseVisitor.h"
#include "frontend/AST.h"

namespace sysy {

class ASTBuilder : public SysYParserBaseVisitor {
public:
  std::unique_ptr<CompUnit> build(SysYParser::CompUnitContext *ctx);

  // Declarations.
  std::any visitDecl(SysYParser::DeclContext *ctx) override;
  std::any visitConstDecl(SysYParser::ConstDeclContext *ctx) override;
  std::any visitVarDecl(SysYParser::VarDeclContext *ctx) override;
  std::any visitConstInitExp(SysYParser::ConstInitExpContext *ctx) override;
  std::any visitConstInitList(SysYParser::ConstInitListContext *ctx) override;
  std::any visitInitExp(SysYParser::InitExpContext *ctx) override;
  std::any visitInitList(SysYParser::InitListContext *ctx) override;
  std::any visitFuncDef(SysYParser::FuncDefContext *ctx) override;

  // Statements.
  std::any visitBlock(SysYParser::BlockContext *ctx) override;
  std::any visitBlockItem(SysYParser::BlockItemContext *ctx) override;
  std::any visitAssignStmt(SysYParser::AssignStmtContext *ctx) override;
  std::any visitExprStmt(SysYParser::ExprStmtContext *ctx) override;
  std::any visitBlockStmt(SysYParser::BlockStmtContext *ctx) override;
  std::any visitIfStmt(SysYParser::IfStmtContext *ctx) override;
  std::any visitWhileStmt(SysYParser::WhileStmtContext *ctx) override;
  std::any visitBreakStmt(SysYParser::BreakStmtContext *ctx) override;
  std::any visitContinueStmt(SysYParser::ContinueStmtContext *ctx) override;
  std::any visitReturnStmt(SysYParser::ReturnStmtContext *ctx) override;

  // Expressions.
  std::any visitExp(SysYParser::ExpContext *ctx) override;
  std::any visitCond(SysYParser::CondContext *ctx) override;
  std::any visitConstExp(SysYParser::ConstExpContext *ctx) override;
  std::any visitLVal(SysYParser::LValContext *ctx) override;
  std::any visitParenExp(SysYParser::ParenExpContext *ctx) override;
  std::any visitLvalExp(SysYParser::LvalExpContext *ctx) override;
  std::any visitNumberExp(SysYParser::NumberExpContext *ctx) override;
  std::any visitNumber(SysYParser::NumberContext *ctx) override;
  std::any visitPrimaryUnary(SysYParser::PrimaryUnaryContext *ctx) override;
  std::any visitCallUnary(SysYParser::CallUnaryContext *ctx) override;
  std::any visitUnaryUnary(SysYParser::UnaryUnaryContext *ctx) override;
  std::any visitMulExp(SysYParser::MulExpContext *ctx) override;
  std::any visitAddExp(SysYParser::AddExpContext *ctx) override;
  std::any visitRelExp(SysYParser::RelExpContext *ctx) override;
  std::any visitEqExp(SysYParser::EqExpContext *ctx) override;
  std::any visitLAndExp(SysYParser::LAndExpContext *ctx) override;
  std::any visitLOrExp(SysYParser::LOrExpContext *ctx) override;

private:
  std::unique_ptr<InitVal> buildInit(SysYParser::InitValContext *ctx);
  std::unique_ptr<InitVal> buildConstInit(SysYParser::ConstInitValContext *ctx);
  void fillVarDef(VarDef &def, antlr4::tree::TerminalNode *ident,
                  const std::vector<SysYParser::ConstExpContext *> &dims,
                  bool hasInit);
};

} // namespace sysy
