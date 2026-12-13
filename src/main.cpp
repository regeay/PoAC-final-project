// Bagel compiler driver.
//
//   compiler <input> [-emit-llvm <output.ll>] [-S <output.asm>]
//
// The input is SysY source, or the textual LLVM IR of a module (as written
// by -emit-llvm).  -emit-llvm writes the module the front end produces, -S
// lowers it to 32-bit x86 MASM assembly through the back end, and
// -emit-opt-llvm writes the IR as the back end has optimized it, which is
// handy when looking at what the optimizer does.

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "backend/Backend.h"
#include "backend/IRParser.h"
#include "frontend/Diagnostics.h"
#include "frontend/Parser.h"
#include "ir/IR.h"

namespace {

struct Options {
  std::string input;
  std::string llvmPath;
  std::string optLlvmPath;
  std::string asmPath;
};

// The output options and where they store their path.
const std::pair<const char *, std::string Options::*> outputOptions[] = {
    {"-emit-llvm", &Options::llvmPath},
    {"-S", &Options::asmPath},
    {"-emit-opt-llvm", &Options::optLlvmPath}};

bool parseOptions(int argc, char *argv[], Options &opts) {
  if (argc < 2 || argv[1][0] == '-') {
    std::cerr << "Usage: compiler <input.sy> [-emit-llvm <output.ll>] "
                 "[-S <output.asm>]\n";
    return false;
  }
  opts.input = argv[1];
  for (int i = 2; i < argc; ++i) {
    const std::string option = argv[i];
    std::string *path = nullptr;
    for (const auto &entry : outputOptions)
      if (option == entry.first)
        path = &(opts.*entry.second);
    if (!path) {
      std::cerr << "Unknown option: " << option << '\n';
      return false;
    }
    if (i + 1 == argc || argv[i + 1][0] == '\0' || argv[i + 1][0] == '-') {
      std::cerr << "Missing output path for " << option << '\n';
      return false;
    }
    *path = argv[++i];
  }
  if (opts.llvmPath.empty() && opts.asmPath.empty() &&
      opts.optLlvmPath.empty()) {
    std::cerr << "Specify an output with -emit-llvm or -S.\n";
    return false;
  }
  return true;
}

// The last path component.
std::string baseName(const std::string &path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool readFile(const std::string &path, std::string &text) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::cerr << "Cannot open file: " << path << '\n';
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  text = buffer.str();
  return true;
}

bool writeFile(const std::string &path, const std::string &text) {
  std::ofstream out(path, std::ios::binary);
  if (!out) {
    std::cerr << "Cannot open output file: " << path << '\n';
    return false;
  }
  out << text;
  out.flush();
  if (!out) {
    std::cerr << "Failed to write output file: " << path << '\n';
    return false;
  }
  return true;
}

std::string printModule(const ir::Module &module) {
  for (ir::Function *fn : module.functions)
    if (!fn->isDeclaration)
      ir::renumberUnnamed(fn);
  std::ostringstream text;
  ir::printModule(module, text);
  return text.str();
}

// Reads the input into an IR module: through the SysY front end, or by
// parsing it as LLVM IR when that is what the file holds.
bool buildModule(const Options &opts, ir::Module &module) {
  std::string source;
  if (!readFile(opts.input, source))
    return false;

  if (ir::IRParser::looksLikeIR(source)) {
    std::string error;
    if (!ir::IRParser::parse(source, module, error)) {
      std::cerr << baseName(opts.input) << ": " << error << '\n';
      return false;
    }
    return true;
  }

  sysy::Diagnostics diag(std::cerr, baseName(opts.input));
  std::istringstream in(source);
  if (!sysy::compileToIR(in, diag, module))
    return false;
  module.sourceFilename = baseName(opts.input);
  return true;
}

} // namespace

int main(int argc, char *argv[]) {
  Options opts;
  if (!parseOptions(argc, argv, opts))
    return 1;

  ir::Module module;
  if (!buildModule(opts, module))
    return 1;

  if (!opts.llvmPath.empty() && !writeFile(opts.llvmPath, printModule(module)))
    return 1;

  if (opts.optLlvmPath.empty() && opts.asmPath.empty())
    return 0;

  backend::optimizeModule(module);
  if (!opts.optLlvmPath.empty() &&
      !writeFile(opts.optLlvmPath, printModule(module)))
    return 1;

  if (!opts.asmPath.empty()) {
    std::string text;
    std::string error;
    if (!backend::emitMasm(module, text, error)) {
      std::cerr << baseName(opts.input) << ": " << error << '\n';
      return 1;
    }
    if (!writeFile(opts.asmPath, text))
      return 1;
  }
  return 0;
}
