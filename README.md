# BagelCompiler

用 C++17 实现的 SysY 整数子集编译器。输入一份 SysY 源程序，可以同时生成 LLVM IR、优化后的 LLVM IR 和 32 位 x86 MASM 汇编。后端也能单独读取本项目生成的文本 IR，便于定位前端和后端的问题。

[语言规范](docs/SysYLanguage.pdf) · [Lab 1 要求](http://47.116.192.243/labs/lab1.html) · [Lab 2 要求](http://47.116.192.243/labs/lab2.html)

## 从源码构建

以下命令在仓库根目录执行，使用 Ubuntu 22.04 和 Bash。构建需要 C++17 编译器、CMake 3.18 或以上版本和 Ninja。仓库已包含 ANTLR4 C++ 运行库和生成的解析器，日常构建无需 Java。

```bash
sudo apt install build-essential cmake ninja-build python3 clang-14 llvm-14 clang-format-14
make compiler
```

默认生成 `build/compiler`。内存有限时，可以用以下命令代替 `make compiler`，限制并行编译任务数。

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
```

<details>
<summary>Windows 构建示例（PowerShell 和 MinGW-w64）</summary>

将 MinGW-w64 的 GCC、G++、CMake 和 Ninja 加入 `PATH`。下列命令将 ANTLR4 动态库的目录加入当前 PowerShell 会话，并用一个最小程序检查汇编生成。

```powershell
cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++
cmake --build build-win --parallel 4
$env:Path = "$PWD\build-win\third_party\antlr4-runtime\runtime;$env:Path"
.\build-win\compiler.exe test/resources/functional/00_main.sy -S build-win/main.asm
```

下文使用的 `sylib.c` 依赖 Unix 头文件。原生 Windows 上运行 MASM 程序时，使用 32 位 MinGW-w64 工具链和 `sylib32.c`。

</details>

## 跑通一个例子

[mixed_rows.sy](test/resources/regression/mixed_rows.sy) 用同一组嵌套花括号初始化全局数组和局部数组。局部数组的首元素来自输入，未显式初始化的元素补零。

```bash
./build/compiler test/resources/regression/mixed_rows.sy \
  -emit-llvm build/rows.ll \
  -emit-opt-llvm build/rows.opt.ll \
  -S build/rows.asm

opt-14 -passes=verify -disable-output build/rows.ll
clang-14 build/rows.ll test/resources/sylib.c -o build/rows
./build/rows < test/resources/regression/mixed_rows.in
echo "$?"
```

输入为 `7`。程序先打印两个数组切片，再返回 `b[0][0][0] + b[0][1][0]`，即 `7 + 3`。最后一行是 `echo "$?"` 显示的退出码。

```text
2: 3 0
2: 4 5
10
```

### 选择输出

输入文件放在第一个参数。至少指定一个输出选项，每个选项后跟一个独立的文件路径，父目录需要事先创建。

| 选项 | 生成内容 | 适合检查 |
| --- | --- | --- |
| `-emit-llvm <路径>` | 前端生成的 LLVM IR | 数组布局、短路求值、分支目标 |
| `-emit-opt-llvm <路径>` | 优化后的 LLVM IR | 局部变量提升、常量折叠、冗余加载消除 |
| `-S <路径>` | 优化后生成的 32 位 MASM | 寄存器分配、栈帧和调用约定 |

要单独调试后端，可直接使用上一步的 IR。解析器只支持本项目使用的 LLVM IR 子集。

```bash
./build/compiler build/rows.ll -S build/from-ir.asm
```

### 运行 MASM

在 Linux 上，先按 [Lab 2 环境说明](http://47.116.192.243/labs/lab2.html) 安装 UASM 2.57、32 位 MinGW-w64、Wine 和 Xvfb。沿用上面生成的 `rows.asm`，运行结果应与 LLVM IR 示例相同。

```bash
uasm -coff -Fobuild/rows.obj build/rows.asm
i686-w64-mingw32-gcc -O2 -c test/resources/sylib32.c -o build/sylib32.o
i686-w64-mingw32-gcc -static build/rows.obj build/sylib32.o \
  -Wl,--stack,16777216 -o build/rows.exe

WINEARCH=win32 WINEPREFIX="$PWD/build/wine32" WINEDEBUG=-all \
  WINEDLLOVERRIDES='mscoree,mshtml=' \
  xvfb-run -a wine build/rows.exe < test/resources/regression/mixed_rows.in
echo "$?"
```

本项目生成的汇编已定义 `_bagel$entry`，可直接链接 [sylib32.c](test/resources/sylib32.c)。运行库负责读写字节流和返回低 8 位退出码。汇编入口切换到独立的 64 MiB 栈，再调用 SysY 的 `main`。

## 测试和提交

| 命令 | 范围 |
| --- | --- |
| `make test` | 运行 [100 个公开用例](test/resources/functional) 的 LLVM IR 测试 |
| `python3 test/integration/run-test.py --test-dir test/resources/regression` | 单独运行 [7 个回归用例](test/resources/regression)，覆盖初始化、短路求值、分支和内存访问等行为 |
| `make format-check` | 使用 `clang-format-14` 检查手写 C++ 代码，跳过生成的解析器 |
| `make package` | 在仓库根目录生成 Gradescope 提交包 `project.zip` |

[测试脚本](test/integration/run-test.py) 先生成 IR，在找到 `opt` 时执行验证，再用 Clang 链接 [sylib.c](test/resources/sylib.c)。每个 `.sy` 可有同名 `.in`，对应的 `.out` 末行必须是退出码。脚本只检查 LLVM IR，修改后端后还需独立汇编、链接并运行 MASM。

调试单个失败用例时，按上面的示例分别运行原始 IR、优化后的 IR 和 MASM。若原始 IR 正确而优化后出错，优先检查优化器。若两份 IR 均正确，继续对照汇编中的地址计算、寄存器和函数调用。

[打包脚本](tools/package.py) 仅收集 `CMakeLists.txt`、`src/` 和 `grammar/`。本地构建请使用完整仓库，包含 `third_party/antlr4-runtime/`。提交前用 `git status` 检查改动，构建目录和提交压缩包均不纳入版本管理。

## 代码导航

从 [src/main.cpp](src/main.cpp) 开始跟踪一次编译。驱动程序先构造内存中的 IR 模块，按需写出原始 IR，再执行优化和目标代码生成。

| 阶段 | 入口 | 主要工作 |
| --- | --- | --- |
| 解析 | [grammar](grammar)、[ASTBuilder.cpp](src/frontend/ASTBuilder.cpp) | ANTLR4 生成语法树，访问者构造 AST |
| 语义分析 | [SemanticAnalyzer.cpp](src/frontend/SemanticAnalyzer.cpp) | 管理作用域、检查类型、计算常量和数组初始化位置 |
| IR 生成 | [IRGenerator.cpp](src/frontend/IRGenerator.cpp)、[IRBuilder.cpp](src/ir/IRBuilder.cpp) | 把表达式和语句转换为基本块与指令 |
| IR 优化 | [Optimizer.cpp](src/backend/Optimizer.cpp) | 简化控制流，将标量局部变量提升为 SSA 值，合并等价计算并清除死代码 |
| 指令选择 | [ISel.cpp](src/backend/ISel.cpp) | 选择 x86 寻址方式，将 φ 节点转换为前驱边上的复制操作 |
| 汇编输出 | [RegAlloc.cpp](src/backend/RegAlloc.cpp)、[Emit.cpp](src/backend/Emit.cpp)、[Backend.cpp](src/backend/Backend.cpp) | 分配寄存器、处理溢出和栈帧，输出 MASM 与运行时辅助函数 |

修改 [语法文件](grammar) 后，安装 Java 运行环境并执行 `make antlr`，将 `grammar/` 和重新生成的 `src/antlr/` 一起提交。修改手写 C++ 后可先执行 `make format`，再重新构建和测试。
