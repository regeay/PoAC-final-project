// Abstract syntax tree for SysY.
//
// The ASTBuilder turns the ANTLR parse tree into these nodes; the semantic
// analyzer then resolves names, checks types and attaches the results to the
// nodes (Expr::type, VarRef::symbol, CallExpr::symbol), and the IR generator
// works only from the annotated AST.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "frontend/SysYTypes.h"

namespace sysy {

struct Expr;
struct VarRef;
struct Symbol;
struct FunctionSymbol;

// Operators of unary and binary expressions.
enum class Operator {
  Add,
  Sub,
  Mul,
  Div,
  Rem,
  Lt,
  Gt,
  Le,
  Ge,
  Eq,
  Ne,
  And, // &&
  Or,  // ||
  Not, // !
  Neg, // unary -
  Pos, // unary +
};

// Flip a comparison as if its operands were swapped.
Operator swapOperands(Operator op);
// The operator that negates a comparison ("a < b" is "!(a >= b)").
Operator negateOperator(Operator op);
bool isComparison(Operator op);
bool isLogical(Operator op);
const char *operatorName(Operator op);

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

struct Expr {
  enum class Kind { IntLiteral, VarRef, Binary, Unary, Call };
  Kind kind;
  int line = 0;
  // Static type after semantic analysis.  Every expression that is used as a
  // value has type int; a VarRef may also denote an array (or part of one).
  Type *type = nullptr;

  explicit Expr(Kind k) : kind(k) {}
  virtual ~Expr() = default;
};

struct IntLiteral : Expr {
  int32_t value = 0;
  IntLiteral() : Expr(Kind::IntLiteral) {}
};

// Ident {[ Exp ]}: a scalar variable, an array element, or an array.
struct VarRef : Expr {
  std::string name;
  std::vector<std::unique_ptr<Expr>> indices;
  Symbol *symbol = nullptr; // resolved by semantic analysis

  VarRef() : Expr(Kind::VarRef) {}
};

struct BinaryExpr : Expr {
  Operator op = Operator::Add;
  std::unique_ptr<Expr> lhs;
  std::unique_ptr<Expr> rhs;

  BinaryExpr() : Expr(Kind::Binary) {}
};

struct UnaryExpr : Expr {
  Operator op = Operator::Neg;
  std::unique_ptr<Expr> operand;

  UnaryExpr() : Expr(Kind::Unary) {}
};

struct CallExpr : Expr {
  std::string callee;
  std::vector<std::unique_ptr<Expr>> args;
  FunctionSymbol *symbol = nullptr; // resolved by semantic analysis

  CallExpr() : Expr(Kind::Call) {}
};

// ---------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------

struct Node {
  int line = 0;
  virtual ~Node() = default;
};

// An initializer: either a single expression or a brace-enclosed list.
struct InitVal {
  int line = 0;
  bool isList = false;
  std::unique_ptr<Expr> expr;                  // when !isList
  std::vector<std::unique_ptr<InitVal>> items; // when isList
};

// One declarator: Ident { '[' ConstExp ']' } [ '=' InitVal ].
struct VarDef {
  std::string name;
  int line = 0;
  std::vector<std::unique_ptr<Expr>> dims;
  bool hasInit = false;
  std::unique_ptr<InitVal> init;

  // Filled in by semantic analysis.
  Type *type = nullptr; // int or an array type
  Symbol *symbol = nullptr;
  // Flat initializer: one entry per int element (one for a scalar), a null
  // entry meaning zero.  Empty when there is no initializer.
  std::vector<Expr *> flatInit;
};

struct Decl : Node {
  enum class Kind { Var, Const };
  Kind kind = Kind::Var;
  bool isConst() const { return kind == Decl::Kind::Const; }
  std::vector<VarDef> defs;

  explicit Decl(bool isConst) : kind(isConst ? Kind::Const : Kind::Var) {}
};

struct Param {
  std::string name;
  int line = 0;
  bool isArray = false;
  std::vector<std::unique_ptr<Expr>> dims; // dimensions after "[]"
};

struct Stmt;

struct Block {
  std::vector<std::unique_ptr<Node>> items; // Decl or Stmt, in source order
};

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

struct Stmt : Node {
  enum class Kind { Assign, Expr, Block, If, While, Break, Continue, Return };
  Kind kind;
  explicit Stmt(Kind k) : kind(k) {}
};

struct AssignStmt : Stmt {
  std::unique_ptr<VarRef> target;
  std::unique_ptr<Expr> value;
  AssignStmt() : Stmt(Kind::Assign) {}
};

struct ExprStmt : Stmt {
  std::unique_ptr<Expr> expr; // null for the empty statement ";"
  ExprStmt() : Stmt(Kind::Expr) {}
};

struct BlockStmt : Stmt {
  std::unique_ptr<Block> body;
  BlockStmt() : Stmt(Kind::Block) {}
};

struct IfStmt : Stmt {
  std::unique_ptr<Expr> cond;
  std::unique_ptr<Stmt> thenStmt;
  std::unique_ptr<Stmt> elseStmt; // null when there is no else
  IfStmt() : Stmt(Kind::If) {}
};

struct WhileStmt : Stmt {
  std::unique_ptr<Expr> cond;
  std::unique_ptr<Stmt> body;
  WhileStmt() : Stmt(Kind::While) {}
};

struct BreakStmt : Stmt {
  BreakStmt() : Stmt(Kind::Break) {}
};

struct ContinueStmt : Stmt {
  ContinueStmt() : Stmt(Kind::Continue) {}
};

struct ReturnStmt : Stmt {
  std::unique_ptr<Expr> value; // null for "return;"
  ReturnStmt() : Stmt(Kind::Return) {}
};

// ---------------------------------------------------------------------------
// Functions and the compilation unit
// ---------------------------------------------------------------------------

struct FuncDef : Node {
  std::string name;
  bool returnsInt = true;
  Type *returnType = nullptr; // int or void, set by semantic analysis
  std::vector<Param> params;
  std::unique_ptr<Block> body;
  FunctionSymbol *symbol = nullptr;
};

struct CompUnit {
  std::vector<std::unique_ptr<Node>> items; // Decl or FuncDef
};

} // namespace sysy
