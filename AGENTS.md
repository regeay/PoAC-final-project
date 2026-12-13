# Lab AGENTS.md — BagelCompiler

## Layout

- `grammar/SysY{Lexer,Parser}.g4` — ANTLR4 grammars; generated code lives in
  `src/antlr/` (regenerate with `make antlr`).
- `src/frontend/` — SysY front end: parser/AST builder, semantic analysis,
  symbol tables, IR generation.
- `src/ir/` — in-memory IR model (`ir::Module/Function/Block/Instruction`),
  IRBuilder, printing.
- `src/backend/` — everything past the front end:
  - `IRParser.{h,cpp}` — parses textual LLVM IR back into the model
    (typed-pointer and opaque-pointer dialects).
  - `Optimizer.cpp` — middle end: CFG simplification, mem2reg, instruction
    combining, GVN with load elimination, dead-code removal.
  - `ISel.{h,cpp}`, `Machine.{h,cpp}`, `RegAlloc.{h,cpp}`, `Emit.{h,cpp}` —
    instruction selection, linear-scan register allocation, x86 expansion,
    peephole, MASM text.
  - `Target.{h,cpp}`, `Backend.{h,cpp}` — symbol naming, the module layout,
    the runtime helpers and the stack the program runs on.
- `test/resources/functional/` — 100 SysY tests with `.in`/`.out`.
- `test/integration/run-test.py` — Lab 1 tests: the emitted LLVM IR is
  verified and run through clang.

## Commands

- Build: `make compiler` (Ninja, Release) or `cmake -S . -B build && cmake
  --build build`.
- Lab 1 tests: `make test` (needs `opt` and `clang` on PATH).
- Package for the autograder: `make package` — zips CMakeLists.txt, `src/`,
  `grammar/`.
- Format: `make format` (clang-format config in `.clang-format`).

## Backend behaviour to keep in mind

- The input of the back end may be front-end IR *or* any textual `.ll` of the
  same subset; `-emit-opt-llvm` writes the IR after `backend::optimizeModule`.
- The MASM subset is the common ground of ml.exe and llvm-ml: no `OPTION`, no
  `.stack`, no `.const`, `EXTERN name:PROC`, case-insensitive symbol
  uniqueness (symbols are mangled with a hash on collision).
- Programs run on a private 64 MiB stack in `.data?` (`_bagel$stack`);
  `_bagel$entry` is what the runtime calls.
- i64 is rejected; i8/i16 are kept zero-extended in 32-bit registers.
- Division/remainder by a constant lowers to magic-number multiplication,
  never to `idiv`; both are fuzz-tested against a C reference.

## Testing beyond `make test`

The full pipeline (100 tests → MASM → ml.exe → run on Windows) and an
ASan/UBSan build over all inputs must stay at 100/100 before any change is
considered done.
