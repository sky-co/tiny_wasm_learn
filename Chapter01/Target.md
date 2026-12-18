add.wat
↓
wat2wasm
↓
读取 .wasm 字节
↓
解析 section 和 opcode
↓
生成 Arm64 机器码
↓
写入可执行内存
↓
调用生成的函数
↓
测试、格式检查、CI

## Shared Parser

Chapter01 uses `ByteReader` from [com/byte_reader.hpp](../com/byte_reader.hpp), the same parser used by Chapter02/03. It only parses the Wasm file; it does not allocate executable memory or invoke the ARM64 JIT.

From the repository root, build and run the sample with AddressSanitizer:

```shell
cmake -S . -B build
cmake --build build --target check-asan
```

This target uses `wat2wasm` to generate `build/chapter01-test/add.wasm` and runs `build/bin/parse_wasm` from that directory. The parser prints the module types, functions, exports, and supported instructions, including `return` and `end` in this sample.

## 执行swq 检查

### Code format

```shell
find -regex '.*\.\(cpp\|hpp\|c\|h\)' -print0 |
  xargs -0 clang-format-19 -style=file --Werror --dry-run
```

```shell
find /home/q491938/work_space/wasm_learn -type f \( -name '*.cpp' -o -name '*.hpp' -o -name '*.c' -o -name '*.h' \) -print0 |
xargs -0 -r -n 1 sh -c '
  clang-format-19 --style=file --Werror --dry-run "$1"
  result=$?
  if [ "$result" -ne 0 ]; then
    printf "\n[FORMAT ERROR] %s\n" "$1"
    exit "$result"
  fi
' sh
```

### Code static checker

Run the repository's configured checks:

```shell
cmake -S . -B build
cmake --build build --target check-tidy
```

Chapter00/01 are analyzed using the host target. JIT chapters, shared headers, and tests use
`--target=aarch64-linux-gnu`, with the installed AArch64 GCC/G++ toolchain providing the target headers.
This is required for platform-specific definitions such as `ucontext_t::uc_mcontext.regs`; on x86_64,
the host signal context has a different layout.

To check a single JIT source, use the same target:

```shell
clang-tidy Chapter02/chapter02_main.cpp -- -std=c++17 --target=aarch64-linux-gnu
```

### Code dynamic checker

```shell
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=address")
```
