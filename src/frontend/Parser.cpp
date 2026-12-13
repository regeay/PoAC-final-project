#include "frontend/Parser.h"

#include <antlr4-runtime.h>

#include "SysYLexer.h"
#include "SysYParser.h"
#include "frontend/ASTBuilder.h"
#include "frontend/IRGenerator.h"
#include "frontend/SemanticAnalyzer.h"

namespace sysy {

namespace {

class SyntaxErrorListener : public antlr4::BaseErrorListener {
public:
  explicit SyntaxErrorListener(Diagnostics &diag) : diag_(diag) {}

  void syntaxError(antlr4::Recognizer *, antlr4::Token *, size_t line,
                   size_t charPositionInLine, const std::string &message,
                   std::exception_ptr) override {
    diag_.error(static_cast<int>(line),
                static_cast<int>(charPositionInLine) + 1, message);
  }

private:
  Diagnostics &diag_;
};

} // namespace

std::unique_ptr<CompUnit> parseSource(std::istream &in, Diagnostics &diag) {
  antlr4::ANTLRInputStream input(in);
  SysYLexer lexer(&input);
  antlr4::CommonTokenStream tokens(&lexer);
  SysYParser parser(&tokens);

  SyntaxErrorListener errors(diag);
  lexer.removeErrorListeners();
  lexer.addErrorListener(&errors);
  parser.removeErrorListeners();
  parser.addErrorListener(&errors);

  SysYParser::CompUnitContext *tree = parser.compUnit();
  if (diag.hasErrors())
    return nullptr;
  return ASTBuilder().build(tree);
}

bool compileToIR(std::istream &in, Diagnostics &diag, ir::Module &module) {
  std::unique_ptr<CompUnit> unit = parseSource(in, diag);
  if (!unit)
    return false;

  TypeTable types;
  SemanticAnalyzer analyzer(types, diag);
  SymbolTable &symbols = analyzer.analyze(*unit);
  if (diag.hasErrors())
    return false;

  IRGenerator generator(symbols, types, module);
  generator.generate(*unit);
  return true;
}

} // namespace sysy
