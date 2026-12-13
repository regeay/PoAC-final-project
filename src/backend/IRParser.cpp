#include "backend/IRParser.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>
#include <unordered_map>
#include <vector>

namespace ir {

namespace {

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------

struct Token {
  enum class Kind { End, Word, Local, Global, Number, String, Punct };
  Kind kind = Kind::End;
  std::string text; // Word / Local / Global: the name; Number: the digits
  int line = 0;
};

bool isIdentStart(char c) {
  return std::isalpha(static_cast<unsigned char>(c)) || c == '$' || c == '.' ||
         c == '_';
}

bool isIdentChar(char c) {
  return isIdentStart(c) || std::isdigit(static_cast<unsigned char>(c));
}

bool isIntTypeName(const std::string &word) {
  if (word.size() < 2 || word[0] != 'i')
    return false;
  for (size_t i = 1; i < word.size(); ++i)
    if (!std::isdigit(static_cast<unsigned char>(word[i])))
      return false;
  return true;
}

bool isAllDigits(const std::string &text) {
  if (text.empty())
    return false;
  for (char c : text)
    if (!std::isdigit(static_cast<unsigned char>(c)))
      return false;
  return true;
}

int hexDigit(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  return (c | 0x20) - 'a' + 10;
}

// Reads the quoted name or string that starts at line[pos] (the quote).
std::string readQuoted(const std::string &line, size_t &pos) {
  std::string out;
  ++pos;
  while (pos < line.size() && line[pos] != '"') {
    if (line[pos] == '\\' && pos + 1 < line.size()) {
      const char next = line[pos + 1];
      if (std::isxdigit(static_cast<unsigned char>(next)) &&
          pos + 2 < line.size() &&
          std::isxdigit(static_cast<unsigned char>(line[pos + 2]))) {
        out += static_cast<char>(hexDigit(next) * 16 + hexDigit(line[pos + 2]));
        pos += 3;
      } else {
        out += next;
        pos += 2;
      }
      continue;
    }
    out += line[pos++];
  }
  if (pos < line.size())
    ++pos;
  return out;
}

// Tokens of one line.  An instruction ends at its first metadata attachment
// ("!name !N"); the brackets still open there are closed implicitly so that
// the parser sees a complete instruction.
std::vector<Token> lexLine(const std::string &line, int lineNo) {
  std::vector<Token> tokens;
  auto add = [&](Token::Kind kind, std::string text) {
    tokens.push_back(Token{kind, std::move(text), lineNo});
  };

  int depth = 0;
  size_t i = 0;
  while (i < line.size()) {
    const char c = line[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
      continue;
    }
    if (c == ';' || c == '!') {
      if (c == '!')
        while (depth-- > 0)
          add(Token::Kind::Punct, ")");
      break;
    }
    if (c == '%' || c == '@') {
      const Token::Kind kind =
          c == '%' ? Token::Kind::Local : Token::Kind::Global;
      ++i;
      if (i < line.size() && line[i] == '"') {
        add(kind, readQuoted(line, i));
      } else {
        const size_t start = i;
        while (i < line.size() && isIdentChar(line[i]))
          ++i;
        add(kind, line.substr(start, i - start));
      }
      continue;
    }
    if (c == '"') {
      add(Token::Kind::String, readQuoted(line, i));
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) || c == '-') {
      const size_t start = i;
      ++i;
      while (i < line.size()) {
        const char d = line[i];
        if (std::isalnum(static_cast<unsigned char>(d)) || d == '.') {
          ++i;
        } else if ((d == '+' || d == '-') && i > start &&
                   std::strchr("eEpP", line[i - 1]) != nullptr) {
          ++i;
        } else {
          break;
        }
      }
      add(Token::Kind::Number, line.substr(start, i - start));
      continue;
    }
    // Before the identifier rule: '.' may start an identifier.
    if (c == '.' && line.compare(i, 3, "...") == 0) {
      add(Token::Kind::Punct, "...");
      i += 3;
      continue;
    }
    if (isIdentStart(c)) {
      const size_t start = i;
      while (i < line.size() && isIdentChar(line[i]))
        ++i;
      add(Token::Kind::Word, line.substr(start, i - start));
      continue;
    }
    if (c == '(' || c == '[' || c == '{')
      ++depth;
    else if (c == ')' || c == ']' || c == '}')
      --depth;
    add(Token::Kind::Punct, std::string(1, c));
    ++i;
  }
  tokens.push_back(Token{Token::Kind::End, "", lineNo});
  return tokens;
}

// Cursor over the tokens of one line.
struct Cursor {
  const std::vector<Token> &t;
  size_t p = 0;

  explicit Cursor(const std::vector<Token> &tokens) : t(tokens) {}

  const Token &peek(size_t ahead = 0) const {
    return t[std::min(p + ahead, t.size() - 1)];
  }
  const Token &get() {
    const Token &token = peek();
    if (p + 1 < t.size())
      ++p;
    return token;
  }
  bool isPunct(const char *text) const {
    return peek().kind == Token::Kind::Punct && peek().text == text;
  }
  bool isWord(const char *text) const {
    return peek().kind == Token::Kind::Word && peek().text == text;
  }
  bool eatPunct(const char *text) {
    if (!isPunct(text))
      return false;
    get();
    return true;
  }
  bool eatWord(const char *text) {
    if (!isWord(text))
      return false;
    get();
    return true;
  }
  // A constant, a name, or a constant expression.
  bool startsValue() const {
    switch (peek().kind) {
    case Token::Kind::Number:
    case Token::Kind::Local:
    case Token::Kind::Global:
      return true;
    case Token::Kind::Punct:
      return isPunct("[");
    case Token::Kind::Word:
      return peek().text == "true" || peek().text == "false" ||
             peek().text == "null" || peek().text == "undef" ||
             peek().text == "poison" || peek().text == "zeroinitializer" ||
             peek().text == "none" || peek().text == "getelementptr" ||
             peek().text == "bitcast" || peek().text == "ptrtoint" ||
             peek().text == "inttoptr" || peek().text == "trunc" ||
             peek().text == "zext" || peek().text == "sext" ||
             (peek().text == "c" && peek(1).kind == Token::Kind::String);
    default:
      return false;
    }
  }
  // void, iN, ptr, an aggregate, or a named type.
  bool startsType() const {
    switch (peek().kind) {
    case Token::Kind::Local:
      return true;
    case Token::Kind::Punct:
      return isPunct("[") || isPunct("<") || isPunct("{");
    case Token::Kind::Word:
      return peek().text == "void" || peek().text == "ptr" ||
             isIntTypeName(peek().text);
    default:
      return false;
    }
  }
};

// The label of a block header line ("name:"), or empty for any other line.
std::string labelOf(const std::string &line) {
  size_t i = 0;
  while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i])))
    ++i;
  const size_t start = i;
  while (i < line.size() && isIdentChar(line[i]))
    ++i;
  if (i == start || i >= line.size() || line[i] != ':')
    return std::string();
  // Only a comment may follow the colon.
  size_t rest = i + 1;
  while (rest < line.size() &&
         std::isspace(static_cast<unsigned char>(line[rest])))
    ++rest;
  if (rest < line.size() && line[rest] != ';')
    return std::string();
  return line.substr(start, i - start);
}

// Brackets left open at the end of `line`, outside strings and comments.
int openDepth(const std::string &line) {
  int depth = 0;
  bool inString = false;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (inString) {
      if (c == '\\')
        ++i;
      else if (c == '"')
        inString = false;
    } else if (c == '"') {
      inString = true;
    } else if (c == ';') {
      break;
    } else if (c == '{' || c == '(' || c == '[') {
      ++depth;
    } else if (c == '}' || c == ')' || c == ']') {
      --depth;
    }
  }
  return depth;
}

std::string trimmed(const std::string &line) {
  size_t begin = 0, end = line.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(line[begin])))
    ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(line[end - 1])))
    --end;
  return line.substr(begin, end - begin);
}

std::string withoutComment(const std::string &line) {
  const size_t pos = line.find(';');
  return pos == std::string::npos ? line : line.substr(0, pos);
}

// Calls that only carry information for tools and generate no code.
bool isToolIntrinsicLine(const std::string &line) {
  static const char *const prefixes[] = {
      "@llvm.dbg.",        "@llvm.lifetime.", "@llvm.experimental.",
      "@llvm.invariant.",  "@llvm.asan.",     "@llvm.msan.",
      "@llvm.tsan.",       "@llvm.ubsan.",    "@llvm.sanitizer.",
      "@llvm.pseudoprobe."};
  for (const char *prefix : prefixes)
    if (line.find(prefix) != std::string::npos)
      return true;
  return false;
}

CmpPred parsePred(const std::string &word) {
  static const std::pair<const char *, CmpPred> table[] = {
      {"eq", CmpPred::EQ},   {"ne", CmpPred::NE},   {"ugt", CmpPred::UGT},
      {"uge", CmpPred::UGE}, {"ult", CmpPred::ULT}, {"ule", CmpPred::ULE},
      {"sgt", CmpPred::SGT}, {"sge", CmpPred::SGE}, {"slt", CmpPred::SLT},
      {"sle", CmpPred::SLE}};
  for (const auto &entry : table)
    if (word == entry.first)
      return entry.second;
  return CmpPred::EQ;
}

const char *const binaryKeywords[] = {"add",  "sub",  "mul",  "sdiv", "udiv",
                                      "srem", "urem", "and",  "or",   "xor",
                                      "shl",  "lshr", "ashr", nullptr};
const Opcode binaryOpcodes[] = {
    Opcode::Add,  Opcode::Sub,  Opcode::Mul, Opcode::SDiv, Opcode::UDiv,
    Opcode::SRem, Opcode::URem, Opcode::And, Opcode::Or,   Opcode::Xor,
    Opcode::Shl,  Opcode::LShr, Opcode::AShr};

// The keyword of a cast instruction or constant expression.
bool castKeyword(const std::string &word, Opcode *op) {
  static const std::pair<const char *, Opcode> casts[] = {
      {"zext", Opcode::ZExt},         {"sext", Opcode::SExt},
      {"trunc", Opcode::Trunc},       {"bitcast", Opcode::BitCast},
      {"ptrtoint", Opcode::PtrToInt}, {"inttoptr", Opcode::IntToPtr},
      {nullptr, Opcode::Ret}};
  for (const auto &cast : casts)
    if (cast.first && word == cast.first) {
      *op = cast.second;
      return true;
    }
  return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

namespace {

class Parser {
public:
  Parser(Module &module, const std::vector<std::string> &lines)
      : module_(module), lines_(lines) {}

  bool run(std::string &error);

private:
  bool parseGlobal(const std::vector<Token> &tokens);
  bool parseFunctionHeader(const std::vector<Token> &tokens, bool definition);
  bool parseFunctionBody(size_t &line);
  bool parseInstruction(const std::vector<Token> &tokens);

  Type *parseType(Cursor &c);
  // A value of type `expected` (null when unknown), written as "type value"
  // or, where the type is implied by the instruction, as a bare value.
  Value *parseValue(Cursor &c, Type *expected);
  Value *parseConstantExpr(Cursor &c);
  Constant *parseInt(const Token &token, Type *type);
  Constant *parseCString(Cursor &c, Type *expected);
  // Skips the words and groups of a parameter or call attribute list.
  void skipAttributes(Cursor &c);

  Value *resolve(const Token &token);
  Function *declareCallee(const std::string &name, Type *ret,
                          const std::vector<Type *> &argTypes);
  Block *blockFor(const Token &token);
  void setName(Value *value, const std::string &name);

  bool fail(int line, const std::string &message);

  Module &module_;
  const std::vector<std::string> &lines_;
  std::string error_;
  Type *opaquePtr_ = nullptr;

  // Globals of the module, and the locals (values and blocks) of the
  // function being parsed, keyed by the text after '%' / '@'.
  std::unordered_map<std::string, Value *> globals_;
  std::unordered_map<std::string, Value *> locals_;
  // Results that a later line of the function defines (a phi may use a value
  // defined further down), and the stand-ins handed out for them until then.
  std::set<std::string> laterResults_;
  std::vector<Instruction *> placeholders_;
  std::unordered_map<size_t, Block *> blockAt_;
  Function *function_ = nullptr;
  Block *block_ = nullptr;
};

bool Parser::fail(int line, const std::string &message) {
  if (error_.empty())
    error_ = "line " + std::to_string(line) + ": " + message;
  return false;
}

void Parser::setName(Value *value, const std::string &name) {
  // A numeric name is an unnamed value's number.
  if (isAllDigits(name))
    value->id = static_cast<unsigned>(std::stoul(name));
  else
    value->name = name;
}

Value *Parser::resolve(const Token &token) {
  const auto &table = token.kind == Token::Kind::Local ? locals_ : globals_;
  auto it = table.find(token.text);
  if (it == table.end()) {
    if (token.kind == Token::Kind::Local && laterResults_.count(token.text)) {
      // Defined further down: the stand-in keeps the name it stands for
      // and is replaced when the function is complete.
      auto *standIn = module_.createInstruction(Opcode::Phi, nullptr);
      standIn->name = token.text;
      placeholders_.push_back(standIn);
      return standIn;
    }
    fail(token.line, std::string("use of undefined value '") +
                         (token.kind == Token::Kind::Local ? "%" : "@") +
                         token.text + "'");
    return nullptr;
  }
  return it->second;
}

Block *Parser::blockFor(const Token &token) {
  Value *value = resolve(token);
  if (!value)
    return nullptr;
  if (value->vkind != ValueKind::Block) {
    fail(token.line, "'" + token.text + "' is not a basic block");
    return nullptr;
  }
  return static_cast<Block *>(value);
}

Function *Parser::declareCallee(const std::string &name, Type *ret,
                                const std::vector<Type *> &argTypes) {
  auto it = globals_.find(name);
  if (it != globals_.end()) {
    if (it->second->vkind == ValueKind::Function)
      return static_cast<Function *>(it->second);
    fail(0, "'" + name + "' is a variable, not a function");
    return nullptr;
  }
  // LLVM lets intrinsic declarations be implied by a call.
  Function *fn = module_.createFunction(ret, argTypes, name);
  globals_.emplace(name, fn);
  return fn;
}

Type *Parser::parseType(Cursor &c) {
  Type *type = nullptr;
  if (c.isWord("void")) {
    c.get();
    type = module_.voidTy;
  } else if (c.peek().kind == Token::Kind::Word &&
             isIntTypeName(c.peek().text)) {
    const unsigned bits =
        static_cast<unsigned>(std::stoul(c.get().text.substr(1)));
    if (bits == 0 || bits > 64)
      return fail(c.peek().line,
                  "integer types wider than 64 bits are not supported"),
             nullptr;
    type = module_.intType(bits);
  } else if (c.isWord("ptr")) {
    c.get();
    if (!opaquePtr_)
      opaquePtr_ = module_.pointerTo(nullptr);
    type = opaquePtr_;
  } else if (c.isPunct("[")) {
    c.get();
    if (c.peek().kind != Token::Kind::Number)
      return fail(c.peek().line, "expected the number of array elements"),
             nullptr;
    const uint64_t count = std::stoull(c.get().text);
    if (!c.eatWord("x"))
      return fail(c.peek().line, "expected 'x' in an array type"), nullptr;
    Type *elem = parseType(c);
    if (!elem || !c.eatPunct("]")) {
      if (error_.empty())
        fail(c.peek().line, "expected ']' after an array type");
      return nullptr;
    }
    type = module_.arrayType(elem, count);
  } else if (c.isPunct("<")) {
    return fail(c.peek().line, "vector types are not supported"), nullptr;
  } else if (c.isPunct("{")) {
    return fail(c.peek().line, "struct types are not supported"), nullptr;
  } else if (c.peek().kind == Token::Kind::Local) {
    return fail(c.peek().line, "named struct types are not supported"), nullptr;
  } else {
    return fail(c.peek().line,
                "expected a type, found '" + c.peek().text + "'"),
           nullptr;
  }
  // A function type, "i32 (ptr, i32, ...)", which mostly appears behind a
  // pointer or in front of a callee.
  if (c.isPunct("(")) {
    c.get();
    std::vector<Type *> params;
    bool varArg = false;
    while (!c.eatPunct(")")) {
      if (c.eatPunct("...")) {
        varArg = true;
        continue;
      }
      while (!c.startsType()) {
        if (c.peek().kind != Token::Kind::Word)
          return fail(c.peek().line, "expected a parameter type"), nullptr;
        c.get();
      }
      Type *param = parseType(c);
      if (!param)
        return nullptr;
      params.push_back(param);
      if (!c.eatPunct(",") && !c.isPunct(")"))
        return fail(c.peek().line, "expected ',' between parameters"), nullptr;
    }
    type = module_.functionType(type, params, varArg);
  }
  while (c.eatPunct("*"))
    type = module_.pointerTo(type);
  return type;
}

Constant *Parser::parseInt(const Token &token, Type *type) {
  if (!type || !type->isInt()) {
    fail(token.line, type ? "integer constant of a non-integer type"
                          : "integer constant of an unknown type");
    return nullptr;
  }
  const std::string &text = token.text;
  uint64_t value = 0;
  size_t i = text[0] == '-' ? 1 : 0;
  if (text.compare(i, 2, "0x") == 0 || text.compare(i, 2, "0X") == 0) {
    for (i += 2; i < text.size(); ++i)
      value = value * 16 + hexDigit(text[i]);
  } else {
    for (; i < text.size(); ++i) {
      if (!std::isdigit(static_cast<unsigned char>(text[i]))) {
        fail(token.line, "floating-point constants are not supported");
        return nullptr;
      }
      value = value * 10 + static_cast<uint64_t>(text[i] - '0');
    }
  }
  if (text[0] == '-')
    value = uint64_t(0) - value;
  return module_.getInt(type, value);
}

Constant *Parser::parseCString(Cursor &c, Type *expected) {
  c.get(); // the 'c' before the string
  if (c.peek().kind != Token::Kind::String)
    return fail(c.peek().line, "expected a string after 'c'"), nullptr;
  const std::string bytes = c.get().text;
  if (!expected || !expected->isArray() || expected->elem->bits != 8 ||
      expected->count < bytes.size())
    return fail(c.peek().line, "the c\"...\" constant does not fit its type"),
           nullptr;
  std::vector<Constant *> elems;
  for (size_t i = 0; i < expected->count; ++i)
    elems.push_back(module_.getInt(
        module_.i8Ty,
        i < bytes.size() ? static_cast<unsigned char>(bytes[i]) : 0));
  return module_.getArray(expected, std::move(elems));
}

Value *Parser::parseConstantExpr(Cursor &c) {
  const std::string op = c.get().text;
  if (op == "getelementptr") {
    c.eatWord("inbounds");
    if (!c.eatPunct("("))
      return fail(c.peek().line, "expected '(' after getelementptr"), nullptr;
    Type *srcTy = parseType(c);
    if (!srcTy || !c.eatPunct(","))
      return fail(c.peek().line, "malformed getelementptr expression"), nullptr;
    Type *ptrTy = parseType(c);
    if (!ptrTy)
      return nullptr;
    Value *base = parseValue(c, ptrTy);
    if (!base)
      return nullptr;

    // The object the address is taken in.  A global is not a "constant" in
    // the sense of Value::isConstant, so it is told apart by its kind here.
    GlobalVariable *global = nullptr;
    int64_t offset = 0;
    // With typed pointers the source type is the global's own type and the
    // first index is 0; with opaque pointers it is the element type the
    // first index steps over.  Both give the same byte offset.
    if (base->vkind == ValueKind::Global) {
      global = static_cast<GlobalVariable *>(base);
    } else if (base->vkind == ValueKind::ConstantExpr) {
      const auto *inner = static_cast<const ConstantExpr *>(base);
      global = inner->global;
      offset = inner->offset;
    } else {
      return fail(c.peek().line,
                  "only getelementptr of a global is supported as a constant"),
             nullptr;
    }

    std::vector<int64_t> indices;
    while (c.eatPunct(",")) {
      Type *indexTy = parseType(c);
      if (!indexTy)
        return nullptr;
      Value *index = parseValue(c, indexTy);
      if (!index || index->vkind != ValueKind::ConstantInt)
        return fail(c.peek().line,
                    "the indices of a constant getelementptr must be "
                    "constant integers"),
               nullptr;
      const auto *ci = static_cast<const ConstantInt *>(index);
      indices.push_back(ci->type->bits >= 64 ? static_cast<int64_t>(ci->value)
                                             : ci->sval());
    }
    if (!c.eatPunct(")"))
      return fail(c.peek().line, "expected ')' after the indices"), nullptr;

    offset += gepConstantOffset(srcTy, indices);
    // The result points to srcTy with the later indices stepped into it.
    Type *pointee = srcTy;
    for (size_t i = 1; i < indices.size(); ++i) {
      if (!pointee->isArray())
        return fail(c.peek().line, "getelementptr index runs past the type"),
               nullptr;
      pointee = pointee->elem;
    }
    // A pointer of the module's own dialect: typed, or opaque in a module
    // that uses opaque pointers.
    const bool opaque = ptrTy->isPointer() && ptrTy->elem == nullptr;
    Type *result = opaque ? opaquePtr_ : module_.pointerTo(pointee);
    return module_.getGlobalOffset(result, global, offset);
  }

  if (op == "bitcast" || op == "ptrtoint" || op == "inttoptr" ||
      op == "trunc" || op == "zext" || op == "sext") {
    if (!c.eatPunct("("))
      return fail(c.peek().line, "expected '(' after " + op), nullptr;
    Type *from = parseType(c);
    if (!from)
      return nullptr;
    Value *value = parseValue(c, from);
    if (!value || !c.eatWord("to"))
      return fail(c.peek().line, "malformed constant expression"), nullptr;
    Type *to = parseType(c);
    if (!to || !c.eatPunct(")"))
      return fail(c.peek().line, "malformed constant expression"), nullptr;
    if (op == "bitcast") {
      if (!from->isPointer() || !to->isPointer()) {
        fail(c.peek().line, "only pointer bitcasts are supported as constants");
        return nullptr;
      }
      if (value->vkind == ValueKind::ConstantExpr) {
        // The same address, as a constant of the other pointer type.
        const auto *inner = static_cast<const ConstantExpr *>(value);
        return module_.getGlobalOffset(to, inner->global, inner->offset);
      }
      return value; // the same address under another pointer type
    }
    const auto *ci = value->vkind == ValueKind::ConstantInt
                         ? static_cast<const ConstantInt *>(value)
                         : nullptr;
    if (!ci)
      return fail(c.peek().line,
                  "the operand of this constant expression must be an integer "
                  "constant"),
             nullptr;
    if (op == "inttoptr") {
      if (!to->isPointer() || ci->value != 0) {
        fail(c.peek().line, "only inttoptr of zero is supported as a constant");
        return nullptr;
      }
      return module_.getNull(to);
    }
    if (op == "ptrtoint") {
      fail(c.peek().line, "addresses are not compile-time constants here");
      return nullptr;
    }
    Opcode opcode;
    if (!castKeyword(op, &opcode)) {
      fail(c.peek().line, "unsupported constant cast");
      return nullptr;
    }
    Constant *folded = foldCast(module_, opcode, ci, to);
    if (!folded) {
      fail(c.peek().line, "unsupported constant cast");
      return nullptr;
    }
    return folded;
  }
  return fail(c.peek().line, "unsupported constant expression '" + op + "'"),
         nullptr;
}

Value *Parser::parseValue(Cursor &c, Type *expected) {
  // Every instruction reads the type of each operand itself, so a value
  // never carries a type here except inside an array constant, whose
  // elements are written as "type value".
  const Token &token = c.peek();
  switch (token.kind) {
  case Token::Kind::Number: {
    Constant *value = parseInt(token, expected ? expected : module_.i32Ty);
    if (value)
      c.get();
    return value;
  }

  case Token::Kind::Word:
    if (token.text == "true" || token.text == "false") {
      c.get();
      return module_.getInt(module_.i1Ty, token.text == "true" ? 1 : 0);
    }
    if (token.text == "null") {
      c.get();
      if (!expected || !expected->isPointer()) {
        fail(token.line, "'null' of a non-pointer type");
        return nullptr;
      }
      return module_.getNull(expected);
    }
    if (token.text == "undef" || token.text == "poison") {
      // Any value is a valid reading; zero is used.
      c.get();
      if (expected && expected->isInt())
        return module_.getInt(expected, 0);
      if (expected && expected->isPointer())
        return module_.getNull(expected);
      fail(token.line, "'" + token.text + "' of an unknown type");
      return nullptr;
    }
    if (token.text == "zeroinitializer" || token.text == "none") {
      c.get();
      if (!expected) {
        fail(token.line, "zero initializer of an unknown type");
        return nullptr;
      }
      return expected->isInt()
                 ? static_cast<Constant *>(module_.getInt(expected, 0))
                 : module_.getZeroInit(expected);
    }
    if (token.text == "getelementptr" || token.text == "bitcast" ||
        token.text == "ptrtoint" || token.text == "inttoptr" ||
        token.text == "trunc" || token.text == "zext" || token.text == "sext")
      return parseConstantExpr(c);
    if (token.text == "c" && c.peek(1).kind == Token::Kind::String)
      return parseCString(c, expected);
    fail(token.line, "unsupported value '" + token.text + "'");
    return nullptr;

  case Token::Kind::Local:
  case Token::Kind::Global:
    c.get();
    return resolve(token);

  case Token::Kind::Punct:
    if (token.text == "[") {
      c.get();
      if (!expected || !expected->isArray()) {
        fail(token.line, "array constant of a non-array type");
        return nullptr;
      }
      if (c.eatPunct("]"))
        return module_.getZeroInit(expected);
      std::vector<Constant *> elems;
      while (true) {
        // Elements are typed; the type has to be the element type.
        Value *elem;
        if (c.startsType()) {
          Type *elemTy = parseType(c);
          if (!elemTy)
            return nullptr;
          if (elemTy != expected->elem) {
            fail(token.line, "the type of an array element does not match");
            return nullptr;
          }
          elem = parseValue(c, elemTy);
        } else {
          elem = parseValue(c, expected->elem);
        }
        if (!elem || !elem->isConstant()) {
          if (elem)
            fail(token.line, "expected a constant array element");
          return nullptr;
        }
        elems.push_back(static_cast<Constant *>(elem));
        if (c.eatPunct("]"))
          break;
        if (!c.eatPunct(",")) {
          fail(c.peek().line, "expected ',' or ']' in an array constant");
          return nullptr;
        }
      }
      if (elems.size() != expected->count) {
        fail(token.line, "the array constant does not match its type");
        return nullptr;
      }
      return module_.getArray(expected, std::move(elems));
    }
    fail(token.line, "unsupported value '" + token.text + "'");
    return nullptr;

  default:
    fail(token.line, "expected a value");
    return nullptr;
  }
}

void Parser::skipAttributes(Cursor &c) {
  // Attributes are words, optionally followed by a number or a parenthesized
  // argument list; they end at the next structural token.
  while (c.peek().kind == Token::Kind::Word && !c.startsType() &&
         !c.startsValue() && !c.isWord("to")) {
    const std::string attribute = c.get().text;
    // Only "align" takes a bare number; after the others (as in "i32 noundef
    // 2") a number is the value itself.
    if (attribute == "align" && c.peek().kind == Token::Kind::Number)
      c.get();
    if (c.isPunct("(")) {
      int depth = 0;
      do {
        if (c.isPunct("("))
          ++depth;
        else if (c.isPunct(")"))
          --depth;
        c.get();
      } while (depth > 0 && c.peek().kind != Token::Kind::End);
    }
  }
}

// ---------------------------------------------------------------------------
// Module level
// ---------------------------------------------------------------------------

bool Parser::parseGlobal(const std::vector<Token> &tokens) {
  Cursor c(tokens);
  const Token name = c.get();
  if (!c.eatPunct("="))
    return fail(name.line, "expected '=' after a global name");

  Linkage linkage = Linkage::External;
  std::string kind;
  while (true) {
    if (c.peek().kind != Token::Kind::Word)
      return fail(c.peek().line, "expected 'global' or 'constant'");
    const std::string word = c.get().text;
    if (word == "global" || word == "constant") {
      kind = word;
      break;
    }
    if (word == "alias" || word == "ifunc")
      return fail(name.line, "global aliases are not supported");
    if (word == "internal")
      linkage = Linkage::Internal;
    else if (word == "private")
      linkage = Linkage::Private;
    else if (word == "extern_weak" || word == "external")
      linkage = Linkage::External;
  }

  Type *type = parseType(c);
  if (!type)
    return false;
  Constant *init = nullptr;
  if (c.startsValue()) {
    Value *value = parseValue(c, type);
    if (!value)
      return false;
    if (!value->isConstant())
      return fail(name.line, "the initializer of a global must be constant");
    init = static_cast<Constant *>(value);
  } else {
    init = type->isInt() ? static_cast<Constant *>(module_.getInt(type, 0))
                         : module_.getZeroInit(type);
  }
  // ", align 4" and the like follow; they carry no information here.

  if (globals_.count(name.text))
    return fail(name.line, "redefinition of '@" + name.text + "'");
  GlobalVariable *g =
      module_.createGlobal(name.text, type, init, kind == "constant", linkage);
  globals_.emplace(name.text, g);
  return true;
}

bool Parser::parseFunctionHeader(const std::vector<Token> &tokens,
                                 bool definition) {
  Cursor c(tokens);
  c.get(); // define / declare

  // Linkage, calling convention and attributes precede the return type.
  bool internal = false;
  while (!c.startsType()) {
    if (c.peek().kind == Token::Kind::Punct && c.isPunct("#")) {
      c.get();
      if (c.peek().kind == Token::Kind::Number)
        c.get();
      continue;
    }
    if (c.peek().kind != Token::Kind::Word)
      return fail(c.peek().line, "expected the return type of the function");
    const std::string word = c.get().text;
    if (word == "internal" || word == "private")
      internal = true;
  }
  Type *ret = parseType(c);
  if (!ret)
    return false;
  if (c.peek().kind != Token::Kind::Global)
    return fail(c.peek().line, "expected the function name");
  const Token name = c.get();
  if (!c.eatPunct("("))
    return fail(name.line, "expected '(' after the function name");

  std::vector<Type *> paramTypes;
  std::vector<std::string> paramNames;
  bool varArg = false;
  while (!c.eatPunct(")")) {
    if (c.eatPunct("...")) {
      varArg = true;
      continue;
    }
    while (!c.startsType()) {
      if (c.peek().kind != Token::Kind::Word)
        return fail(c.peek().line, "expected a parameter type");
      c.get();
    }
    Type *type = parseType(c);
    if (!type)
      return false;
    paramTypes.push_back(type);
    // Attributes, then the optional parameter name.
    skipAttributes(c);
    std::string paramName;
    if (c.peek().kind == Token::Kind::Local)
      paramName = c.get().text;
    skipAttributes(c);
    paramNames.push_back(paramName);
    if (!c.eatPunct(",") && !c.isPunct(")"))
      return fail(c.peek().line, "expected ',' between parameters");
  }

  Function *fn = module_.getFunction(name.text);
  if (fn) {
    if (!fn->isDeclaration)
      return fail(name.line, "redefinition of '@" + name.text + "'");
    fn->type = module_.functionType(ret, paramTypes, varArg);
  } else {
    fn = module_.createFunction(ret, paramTypes, name.text);
    fn->type = module_.functionType(ret, paramTypes, varArg);
    globals_.emplace(name.text, fn);
  }
  fn->isDeclaration = !definition;
  fn->linkage = internal ? Linkage::Internal : Linkage::External;
  function_ = fn;

  locals_.clear();
  if (definition)
    for (size_t i = 0; i < paramTypes.size(); ++i) {
      Argument *arg = module_.createArgument(fn, paramTypes[i], std::string());
      setName(arg, paramNames[i]);
      if (!paramNames[i].empty())
        locals_.emplace(paramNames[i], arg);
    }
  return true;
}

bool Parser::parseFunctionBody(size_t &line) {
  // An instruction may span lines: a switch lists its cases one per line.
  // The lines are joined until their brackets balance.
  auto joined = [&](size_t &i) {
    std::string text = withoutComment(lines_[i]);
    int depth = openDepth(text);
    while (depth > 0 && i + 1 < lines_.size()) {
      ++i;
      text += " " + withoutComment(lines_[i]);
      depth += openDepth(lines_[i]);
    }
    return trimmed(text);
  };

  // Where each block starts, in the order of the text.  An unnamed block is
  // referred to by the number it takes in the sequence of unnamed values:
  // the arguments, then unnamed results and blocks in their order.
  struct Start {
    size_t line;
    std::string label; // empty for an unnamed block
    unsigned number = 0;
  };
  std::vector<Start> starts;
  unsigned next = 0;
  for (const Argument *arg : function_->args)
    if (arg->name.empty())
      ++next;
  auto noteNumber = [&next](const std::string &name) {
    if (isAllDigits(name))
      next = std::max(next, static_cast<unsigned>(std::stoul(name)) + 1);
  };
  bool startsBlock = true;
  for (size_t i = line; i < lines_.size();) {
    const size_t first = i;
    const std::string text = joined(i);
    ++i;
    if (text == "}")
      break;
    if (text.empty() || isToolIntrinsicLine(text))
      continue;
    const std::string label = labelOf(text);
    if (!label.empty()) {
      starts.push_back(Start{first, label});
      noteNumber(label);
      startsBlock = false;
      continue;
    }
    if (startsBlock) {
      starts.push_back(Start{first, std::string(), next});
      startsBlock = false;
    }
    // An instruction line: "%name = opcode ...".
    size_t pos = 0;
    if (text[0] == '%') {
      pos = 1;
      const size_t begin = pos;
      while (pos < text.size() && isIdentChar(text[pos]))
        ++pos;
      const std::string name = text.substr(begin, pos - begin);
      noteNumber(name);
      laterResults_.insert(name);
    }
    pos = text.find(' ', pos);
    const size_t opStart = text.find_first_not_of(' ', pos);
    const size_t opEnd = text.find(' ', opStart);
    const std::string opcode = text.substr(
        opStart, opEnd == std::string::npos ? opEnd : opEnd - opStart);
    if (opcode == "ret" || opcode == "br" || opcode == "switch" ||
        opcode == "unreachable" || opcode == "invoke" || opcode == "resume" ||
        opcode == "callbr" || opcode == "catchret" || opcode == "cleanupret")
      startsBlock = true;
  }
  // The blocks exist before any instruction is read, so that branches and
  // phi nodes may name blocks defined further down.
  for (const Start &start : starts) {
    Block *block = module_.createBlock(function_, std::string());
    if (start.label.empty()) {
      block->id = start.number;
      locals_.emplace(std::to_string(start.number), block);
    } else {
      setName(block, start.label);
      locals_.emplace(start.label, block);
    }
    blockAt_[start.line] = block;
  }

  block_ = nullptr;
  for (; line < lines_.size(); ++line) {
    const size_t first = line;
    const std::string text = joined(line);
    if (text == "}") {
      ++line;
      // Forward references point at stand-ins; now the results exist.
      for (Block *block : function_->blocks)
        for (Instruction *inst : block->insts)
          for (unsigned i = 0; i < inst->operands.size(); ++i) {
            Value *operand = inst->operands[i];
            const auto it =
                std::find(placeholders_.begin(), placeholders_.end(), operand);
            if (it == placeholders_.end())
              continue;
            const auto real = locals_.find(operand->name);
            if (real == locals_.end() ||
                real->second->vkind != ValueKind::Instruction) {
              return fail(0, "use of undefined value '%" + operand->name + "'");
            }
            inst->setOperand(i, real->second);
          }
      for (Instruction *standIn : placeholders_)
        module_.eraseInstruction(standIn);
      placeholders_.clear();
      return true;
    }
    if (text.empty() || isToolIntrinsicLine(text))
      continue;
    // A block header, or an instruction after a terminator, starts a block.
    const auto start = blockAt_.find(first);
    if (start != blockAt_.end())
      block_ = start->second;
    // The header line itself holds no instruction.
    if (!labelOf(text).empty())
      continue;
    if (!parseInstruction(lexLine(text, static_cast<int>(line) + 1)))
      return false;
  }
  return fail(static_cast<int>(line), "unterminated function body");
}

// ---------------------------------------------------------------------------
// Instructions
// ---------------------------------------------------------------------------

bool Parser::parseInstruction(const std::vector<Token> &tokens) {
  Cursor c(tokens);
  std::string resultName;
  if (c.peek().kind == Token::Kind::Local) {
    resultName = c.get().text;
    if (!c.eatPunct("="))
      return fail(c.peek().line, "expected '=' after a value name");
  }
  if (c.peek().kind != Token::Kind::Word)
    return fail(c.peek().line, "expected an instruction");
  // The tail-call marker stands between the result and the opcode.
  while (c.isWord("tail") || c.isWord("musttail") || c.isWord("notail"))
    c.get();
  const int lineNo = c.peek().line;
  const std::string keyword = c.get().text;

  auto make = [&](Opcode op, Type *type) {
    return module_.createInstruction(op, type);
  };
  // Registers the instruction under its result name and appends it.
  auto finish = [&](Instruction *inst, std::vector<Value *> operands) {
    inst->initOperands(std::move(operands));
    if (!resultName.empty()) {
      setName(inst, resultName);
      locals_[resultName] = inst;
    }
    block_->insts.push_back(inst);
    inst->parent = block_;
    return true;
  };
  auto expectComma = [&]() {
    return c.eatPunct(",") ||
           fail(c.peek().line, "expected ',' in '" + keyword + "'");
  };
  auto labelOperand = [&]() -> Block * {
    c.eatWord("label");
    if (c.peek().kind != Token::Kind::Local) {
      fail(c.peek().line, "expected a block label in '" + keyword + "'");
      return nullptr;
    }
    return blockFor(c.get());
  };
  auto alignSuffix = [&]() {
    if (c.eatPunct(",")) {
      c.get(); // align
      if (c.peek().kind == Token::Kind::Number)
        c.get();
    }
  };

  int binary = -1;
  for (int i = 0; binaryKeywords[i]; ++i)
    if (keyword == binaryKeywords[i])
      binary = i;

  if (binary >= 0) {
    // Wrapping is the default; the flags only matter to the optimizer.
    unsigned flags = 0;
    while (true) {
      if (c.eatWord("nsw"))
        flags |= FlagNSW;
      else if (c.eatWord("nuw"))
        flags |= FlagNUW;
      else if (c.eatWord("exact"))
        flags |= FlagExact;
      else
        break;
    }
    Type *type = parseType(c);
    if (!type)
      return false;
    Value *lhs = parseValue(c, type);
    if (!lhs || !expectComma())
      return false;
    Value *rhs = parseValue(c, type);
    if (!rhs)
      return false;
    Instruction *inst = make(binaryOpcodes[binary], type);
    inst->flags = flags;
    return finish(inst, {lhs, rhs});
  }

  if (keyword == "icmp") {
    if (c.peek().kind != Token::Kind::Word)
      return fail(c.peek().line, "expected a comparison predicate");
    const CmpPred pred = parsePred(c.get().text);
    Type *type = parseType(c);
    if (!type)
      return false;
    Value *lhs = parseValue(c, type);
    if (!lhs || !expectComma())
      return false;
    Value *rhs = parseValue(c, type);
    if (!rhs)
      return false;
    Instruction *inst = make(Opcode::ICmp, module_.i1Ty);
    inst->pred = pred;
    return finish(inst, {lhs, rhs});
  }

  if (keyword == "alloca") {
    while (!c.startsType()) {
      if (c.peek().kind != Token::Kind::Word)
        return fail(c.peek().line, "expected the allocated type");
      c.get();
    }
    Type *type = parseType(c);
    if (!type)
      return false;
    if (c.eatPunct(",")) {
      // Either "align N" or an element count followed by "align N".
      if (c.startsType()) {
        Type *countTy = parseType(c);
        Value *count = countTy ? parseValue(c, countTy) : nullptr;
        if (!count || count->vkind != ValueKind::ConstantInt ||
            static_cast<const ConstantInt *>(count)->value != 1)
          return fail(c.peek().line,
                      "allocations of run-time size are not supported");
        if (c.eatPunct(",")) {
          c.get();
          if (c.peek().kind == Token::Kind::Number)
            c.get();
        }
      } else {
        c.get();
        if (c.peek().kind == Token::Kind::Number)
          c.get();
      }
    }
    // In a module with opaque pointers every pointer is "ptr".
    Instruction *inst =
        make(Opcode::Alloca, opaquePtr_ ? opaquePtr_ : module_.pointerTo(type));
    inst->srcTy = type;
    return finish(inst, {});
  }

  if (keyword == "load") {
    c.eatWord("volatile");
    c.eatWord("atomic");
    Type *type = parseType(c);
    if (!type || !expectComma())
      return false;
    Type *ptrTy = parseType(c);
    if (!ptrTy)
      return false;
    Value *ptr = parseValue(c, ptrTy);
    if (!ptr)
      return false;
    alignSuffix();
    return finish(make(Opcode::Load, type), {ptr});
  }

  if (keyword == "store") {
    c.eatWord("volatile");
    c.eatWord("atomic");
    Type *type = parseType(c);
    if (!type)
      return false;
    Value *value = parseValue(c, type);
    if (!value || !expectComma())
      return false;
    Type *ptrTy = parseType(c);
    if (!ptrTy)
      return false;
    Value *ptr = parseValue(c, ptrTy);
    if (!ptr)
      return false;
    alignSuffix();
    return finish(make(Opcode::Store, module_.voidTy), {value, ptr});
  }

  if (keyword == "getelementptr") {
    const bool inbounds = c.eatWord("inbounds");
    Type *srcTy = parseType(c);
    if (!srcTy || !expectComma())
      return false;
    Type *ptrTy = parseType(c);
    if (!ptrTy)
      return false;
    Value *base = parseValue(c, ptrTy);
    if (!base)
      return false;
    std::vector<Value *> ops{base};
    while (c.eatPunct(",")) {
      Type *indexTy = parseType(c);
      if (!indexTy)
        return false;
      Value *index = parseValue(c, indexTy);
      if (!index)
        return false;
      ops.push_back(index);
    }
    // The first index steps whole objects; each later one steps one level
    // into the type.
    Type *pointee = srcTy;
    for (size_t i = 2; i < ops.size(); ++i) {
      if (!pointee->isArray())
        return fail(lineNo, "getelementptr index runs past the type");
      pointee = pointee->elem;
    }
    const bool opaque = ptrTy->isPointer() && ptrTy->elem == nullptr;
    if (opaque && !opaquePtr_)
      opaquePtr_ = module_.pointerTo(nullptr);
    Instruction *inst = make(Opcode::GetElementPtr,
                             opaque ? opaquePtr_ : module_.pointerTo(pointee));
    inst->srcTy = srcTy;
    inst->flags = inbounds ? FlagInbounds : 0;
    return finish(inst, ops);
  }

  if (keyword == "br") {
    if (c.isWord("label")) {
      Block *dest = labelOperand();
      if (!dest)
        return false;
      Instruction *inst = make(Opcode::Br, module_.voidTy);
      inst->blocks = {dest};
      return finish(inst, {});
    }
    c.eatWord("i1");
    Value *cond = parseValue(c, module_.i1Ty);
    Block *ifTrue = cond && expectComma() ? labelOperand() : nullptr;
    Block *ifFalse = ifTrue && expectComma() ? labelOperand() : nullptr;
    if (!ifFalse)
      return false;
    Instruction *inst = make(Opcode::CondBr, module_.voidTy);
    inst->blocks = {ifTrue, ifFalse};
    return finish(inst, {cond});
  }

  if (keyword == "switch") {
    Type *type = parseType(c);
    if (!type)
      return false;
    Value *value = parseValue(c, type);
    if (!value || !expectComma())
      return false;
    Block *def = labelOperand();
    if (!def)
      return false;
    if (!c.eatPunct("[")) {
      fail(c.peek().line, "expected '[' after the default label");
      return false;
    }
    std::vector<Value *> ops{value};
    std::vector<Block *> blocks{def};
    while (!c.eatPunct("]")) {
      Type *caseTy = parseType(c);
      Value *caseValue = caseTy ? parseValue(c, caseTy) : nullptr;
      if (!caseValue || !expectComma())
        return false;
      Block *dest = labelOperand();
      if (!dest)
        return false;
      ops.push_back(caseValue);
      blocks.push_back(dest);
    }
    Instruction *inst = make(Opcode::Switch, module_.voidTy);
    inst->blocks = std::move(blocks);
    return finish(inst, std::move(ops));
  }

  if (keyword == "ret") {
    if (c.eatWord("void"))
      return finish(make(Opcode::Ret, module_.voidTy), {});
    Type *type = parseType(c);
    if (!type)
      return false;
    Value *value = parseValue(c, type);
    return value ? finish(make(Opcode::Ret, module_.voidTy), {value}) : false;
  }

  if (keyword == "unreachable")
    return finish(make(Opcode::Unreachable, module_.voidTy), {});

  if (keyword == "call") {
    // "tail call", calling conventions and parameter and return attributes.
    while (!c.startsType()) {
      if (c.peek().kind == Token::Kind::Punct && c.isPunct("#")) {
        c.get();
        if (c.peek().kind == Token::Kind::Number)
          c.get();
        continue;
      }
      if (c.peek().kind != Token::Kind::Word)
        return fail(c.peek().line, "expected the return type of the call");
      c.get();
    }
    Type *ret = parseType(c);
    if (!ret)
      return false;
    // A vararg callee is preceded by its whole function type, as in
    // "call i32 (ptr, ...) @printf"; the argument list has the rest.
    if (ret->isFunction())
      ret = ret->ret;
    if (c.peek().kind != Token::Kind::Global &&
        c.peek().kind != Token::Kind::Local)
      return fail(c.peek().line, "expected the callee of the call");
    const Token callee = c.get();
    if (!c.eatPunct("("))
      return fail(c.peek().line, "expected '(' after the callee");

    std::vector<Type *> argTypes;
    std::vector<Value *> args;
    while (!c.eatPunct(")")) {
      if (c.eatPunct("..."))
        continue;
      if (!c.startsType())
        return fail(c.peek().line, "expected an argument type");
      Type *type = parseType(c);
      if (!type)
        return false;
      // Attributes sit between the type and the value.
      while (c.peek().kind == Token::Kind::Word && !c.startsValue())
        skipAttributes(c);
      Value *arg = c.startsValue() ? parseValue(c, type) : nullptr;
      if (!arg) {
        // A type without a value repeats a declared parameter: the argument
        // is undefined then, and zero stands in for it.
        if (!type->isPointer() && !type->isInt()) {
          fail(c.peek().line, "expected an argument value");
          return false;
        }
        arg = type->isPointer() ? static_cast<Value *>(module_.getNull(type))
                                : static_cast<Value *>(module_.getInt(type, 0));
      }
      argTypes.push_back(type);
      args.push_back(arg);
      if (!c.eatPunct(",") && !c.isPunct(")"))
        return fail(c.peek().line, "expected ',' between arguments");
    }

    Value *calleeValue = nullptr;
    if (callee.kind == Token::Kind::Global) {
      Function *fn = declareCallee(callee.text, ret, argTypes);
      if (!fn)
        return false;
      calleeValue = fn;
    } else {
      calleeValue = resolve(callee);
      if (!calleeValue)
        return false;
    }
    std::vector<Value *> operands{calleeValue};
    operands.insert(operands.end(), args.begin(), args.end());
    return finish(make(Opcode::Call, ret), std::move(operands));
  }

  if (keyword == "phi") {
    while (c.peek().kind == Token::Kind::Word && !c.startsType())
      c.get(); // fast-math flags
    Type *type = parseType(c);
    if (!type)
      return false;
    std::vector<Value *> ops;
    std::vector<Block *> blocks;
    while (c.isPunct("[")) {
      c.get();
      Value *value = parseValue(c, type);
      if (!value || !expectComma())
        return false;
      Block *from = labelOperand();
      if (!from)
        return false;
      if (!c.eatPunct("]")) {
        fail(c.peek().line, "expected ']' after a phi incoming value");
        return false;
      }
      ops.push_back(value);
      blocks.push_back(from);
      c.eatPunct(",");
    }
    Instruction *inst = make(Opcode::Phi, type);
    inst->blocks = std::move(blocks);
    return finish(inst, std::move(ops));
  }

  if (keyword == "select") {
    while (c.peek().kind == Token::Kind::Word && !c.startsType())
      c.get(); // fast-math flags
    Type *condTy = parseType(c);
    if (!condTy)
      return false;
    Value *cond = parseValue(c, condTy);
    Type *type = cond && expectComma() ? parseType(c) : nullptr;
    Value *ifTrue = type ? parseValue(c, type) : nullptr;
    Type *falseTy = ifTrue && expectComma() ? parseType(c) : nullptr;
    Value *ifFalse = falseTy ? parseValue(c, falseTy) : nullptr;
    if (!ifFalse)
      return false;
    return finish(make(Opcode::Select, type), {cond, ifTrue, ifFalse});
  }

  Opcode castOpcode;
  if (castKeyword(keyword, &castOpcode)) {
    Type *from = parseType(c);
    if (!from)
      return false;
    Value *value = parseValue(c, from);
    if (!value || !c.eatWord("to"))
      return fail(c.peek().line, "expected 'to' in a cast");
    Type *to = parseType(c);
    if (!to)
      return false;
    return finish(make(castOpcode, to), {value});
  }

  if (keyword == "freeze") {
    // Every value read here is well defined, so freeze is the identity.
    Type *from = parseType(c);
    Value *value = from ? parseValue(c, from) : nullptr;
    if (!value)
      return false;
    if (!resultName.empty())
      locals_[resultName] = value;
    return true;
  }

  if (keyword == "fadd" || keyword == "fsub" || keyword == "fmul" ||
      keyword == "fdiv" || keyword == "frem" || keyword == "fneg" ||
      keyword == "fcmp")
    return fail(lineNo, "floating-point instructions are not supported");
  return fail(lineNo, "unsupported instruction '" + keyword + "'");
}

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------

bool Parser::run(std::string &error) {
  // Metadata and attribute groups may wrap over several lines; they are
  // skipped as a whole by following the nesting of their brackets.
  auto balancedSkip = [&](size_t &i) {
    int depth = openDepth(lines_[i]);
    ++i;
    while (depth > 0 && i < lines_.size()) {
      depth += openDepth(lines_[i]);
      ++i;
    }
  };

  for (size_t i = 0; i < lines_.size();) {
    const std::string raw = lines_[i];
    const std::string line = trimmed(withoutComment(raw));
    const int lineNo = static_cast<int>(i) + 1;
    if (line.empty() || isToolIntrinsicLine(line)) {
      ++i;
      continue;
    }
    const std::vector<Token> tokens = lexLine(raw, lineNo);

    bool ok = true;
    if (line[0] == '!' || line.rfind("attributes ", 0) == 0) {
      balancedSkip(i);
    } else if (line.rfind("source_filename", 0) == 0) {
      const size_t quote = line.find('"');
      if (quote != std::string::npos) {
        size_t pos = quote;
        module_.sourceFilename = readQuoted(line, pos);
      }
      ++i;
    } else if (line.rfind("target ", 0) == 0 ||
               line.rfind("module asm", 0) == 0 || line[0] == '$' ||
               line.rfind("uselistorder", 0) == 0 ||
               line.rfind("deplibs", 0) == 0) {
      ++i;
    } else if (line[0] == '%') {
      ok = fail(lineNo, "named struct types are not supported");
    } else if (line[0] == '@') {
      ok = parseGlobal(tokens);
      ++i;
    } else if (line.rfind("declare", 0) == 0) {
      ok = parseFunctionHeader(tokens, false);
      ++i;
    } else if (line.rfind("define", 0) == 0) {
      ok = parseFunctionHeader(tokens, true);
      ++i;
      if (ok)
        ok = parseFunctionBody(i);
    } else {
      ok = fail(lineNo, "unrecognized line at module level");
    }
    if (!ok) {
      error = error_;
      return false;
    }
  }
  // The dialect of a module shows in its first "ptr"; the globals, which
  // come first in the text, get their pointer type afterwards.
  if (opaquePtr_)
    for (GlobalVariable *g : module_.globals)
      g->type = opaquePtr_;
  return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------

bool IRParser::parse(const std::string &text, Module &module,
                     std::string &error) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start <= text.size()) {
    const size_t end = text.find('\n', start);
    std::string line = text.substr(
        start, end == std::string::npos ? std::string::npos : end - start);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    lines.push_back(line);
    if (end == std::string::npos)
      break;
    start = end + 1;
  }
  Parser parser(module, lines);
  if (parser.run(error))
    return true;
  return false;
}

bool IRParser::looksLikeIR(const std::string &text) {
  size_t start = 0;
  while (start <= text.size()) {
    const size_t end = text.find('\n', start);
    const std::string line = trimmed(withoutComment(text.substr(
        start, end == std::string::npos ? std::string::npos : end - start)));
    if (!line.empty()) {
      static const char *const prefixes[] = {
          "source_filename", "target ", "define ", "declare ", "attributes ",
          "module asm",      "$",       "%",       "!",        "uselistorder",
          "deplibs",         "@"};
      for (const char *prefix : prefixes)
        if (line.rfind(prefix, 0) == 0)
          return true;
      return false;
    }
    if (end == std::string::npos)
      break;
    start = end + 1;
  }
  return false;
}

} // namespace ir
