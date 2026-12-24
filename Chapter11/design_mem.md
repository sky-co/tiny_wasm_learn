# Chapter11：Linear Memory 设计

## 1. 目标与范围

本章为当前 AArch64 JIT 增加 WebAssembly linear memory，完成 memory/data section、load/store、`memory.size`/`memory.grow` 和内存越界 trap，并通过 Chapter11 的四组测试。

建议第一阶段只支持 **Wasm32、单个非共享、模块内部定义的 memory**。明确拒绝尚未支持的 memory import、多 memory、memory64、shared memory、bulk memory 等形式，避免把不支持的输入当作有效模块继续执行。

术语：memory 的地址是相对于 linear memory 起点的**字节偏移**，不是宿主指针；一页为 65536 字节。Wasm32 的页数上限为 65536 页，完整的 4 GiB 字节大小需要至少 64 位表示。

## 2. 与 WAMR 模型的关系及整体内存布局

WAMR 将 linear memory 表示为可增长的连续字节数组，实例记录页数、最大页数和数据起止地址；同时区分运行时堆、操作数栈和 linear memory。本项目可以借鉴这种职责划分，不必照搬其完整实现：

```text
模块实例 CompiledModule
├── globals：global 的运行时值
├── elements / entries：函数表与 JIT 函数入口
├── code：可执行机器码
└── LinearMemory（地址稳定）
    ├── 当前页数 / 最大页数
    └── bytes ──> [data 初始化字节 | 其他初始字节 | 后续增长的字节]

函数调用时：参数和 locals 使用连续 8 字节槽位，操作数使用宿主栈上的 16 字节槽位。
```

为覆盖上游 Learn target 中 local、table、global 和 linear memory 的整体布局要求，本项目采用以下职责划分。这里是宿主存储的逻辑布局，不是把所有对象放入 Wasm linear memory：

| 区域 | 存储位置与布局 | 生命周期与访问方式 |
| --- | --- | --- |
| 参数与 locals | 连续 `uint64_t` 槽位，每槽 8 字节；参数在前，声明的 locals 在后，locals 初始为零 | 每次调用独立；顶层调用由宿主分配，JIT 内部调用在宿主栈分配；当前 JIT 以 `x0` 指向槽位起点 |
| 操作数栈 | 宿主栈上每值占 `Slot_Size = 16` 字节，值保存在槽位中的 64 位位置 | 每次调用使用自己的栈区；由 `sp` 和编译期栈深管理，保持 16 字节对齐；不能按 locals 的 8 字节步长访问 |
| globals | `CompiledModule::globals` 中的类型、可变性和 64 位运行时值，不占用 linear memory | 实例生命周期；不可变值可嵌入机器码，可变值通过值地址访问；编译前完成存储初始化，此后不能重分配这些槽位 |
| table 与 JIT entries | `elements` 保存函数索引，`entries` 保存签名、槽位数与机器码入口 | 实例生命周期；`call_indirect` 先检查表索引和签名，再经 entry 调用；编译前固定 entry 数量，保证嵌入的 entry 单元地址稳定 |
| linear memory | 独立分配的 `LinearMemory` 对象拥有按页清零的连续字节缓冲区，active data 写入指定偏移 | 实例生命周期；Wasm 指令只使用字节偏移，检查后转换为宿主地址；对象地址稳定，缓冲区基址可因 grow 改变 |
| JIT code | `ExecutableBuffer` 中的机器码，与实例数据及两类槽位分离 | 实例生命周期；代码生成完成后设为可执行，实例数据仍须可写 |

当前 JIT 的函数入口约定是 `uint64_t (*)(uint64_t *slots)`：`x0` 入参是参数与 locals 指针，返回时是结果。JIT 内部调用需要保存调用方的 `x0` 和 `x30`，建立被调用方槽位区，调用后先暂存返回值，再恢复调用方状态并将结果放回操作数栈。i32 值使用槽位的低 32 位，不能把槽位宽度当作 Wasm 值的位宽。

应用编译器可能在 linear memory 内安排静态数据、辅助栈和应用堆，但本章不需要替应用划分区域或提供 `malloc`。linear memory 不是宿主操作数栈，也不是 JIT 可执行代码缓冲区。

## 3. 现状与改动点

| 位置 | 当前状态 | 实现建议 |
| --- | --- | --- |
| [data_types.hpp](../com/data_types.hpp) | `LinearMemory` 页数为 `uint32_t`，拥有独立缓冲区及稳定的 `base` / `byte_size` 单元；`CompiledModule::memory` 独立分配 | 可进一步区分解析描述和运行时实例；新增内存操作必须维持基址、长度与缓冲区的一致性 |
| [byte_reader.hpp](../com/byte_reader.hpp) | limits 已按 u32 LEB128 解码并校验数量、标志、范围；data offset 仍按单字节读取，segment 形式校验未完成 | 补齐 data offset 表达式和 segment 形式解析；不支持的格式明确失败 |
| [byte_reader.hpp](../com/byte_reader.hpp) | 本章所需 load/store 已读取 memarg 并校验 alignment；size/grow 已解码并校验索引 0 | 扩展指令时复用解码约束，接受不超过自然对齐的合法提示 |
| [wasm_helper.hpp](../com/wasm_helper.hpp) | load/store 已进行运行时宽位边界检查，读取最新基址并访问内存；store 消耗两个槽位 | 维持窄访问的扩展/截断语义及越界 store 不部分写入 |
| [wasm_helper.hpp](../com/wasm_helper.hpp) | `BuildJITModule` 已调用初始化；size/grow 已实现，增长后刷新基址和长度，失败返回 `-1` | 继续完善实例化校验及构建错误传播，不能留下可执行的部分成功模块 |
| [data_types.hpp](../com/data_types.hpp) 和 [wasm_helper.hpp](../com/wasm_helper.hpp) | 已有 `MemoryOutOfBounds`、显式 `BRK` 和测试文本映射 | 保留显式边界检查，避免把宿主错误当作 Wasm trap |

`ReadU8` 现已在截断时抛错，u32 LEB128 已限制编码长度及高位；其他解析路径仍有仅输出日志的错误处理，section/function 边界和初始化表达式校验也尚未完整。继续实现时应让这些错误明确失败，并阻止构建和执行。

## 4. 数据结构建议

以下是**示意接口**，不是可直接粘贴编译的完整实现：

```cpp
struct MemoryType {
    uint32_t min_pages;
    std::optional<uint32_t> max_pages;
};

struct DataSegment {
    uint32_t memory_index;
    Instruction offset_expr;   // 第一阶段仅接受 i32.const
    std::vector<uint8_t> bytes;
};

struct LinearMemory {
    uint32_t max_pages;        // 由声明上限与 Wasm32 上限确定
    std::vector<uint8_t> bytes;
    // 当前页数可由 bytes.size() / 65536 得到。
};

struct CompiledModule {
    // ... existing fields ...
    std::unique_ptr<LinearMemory> memory; // 无 memory 时为空
};
```

约束：

- 有声明的最大值时校验 `min <= max <= 65536`；没有声明最大值时仍受 Wasm32 上限约束。实际资源不足可以导致实例化或增长失败，不能假设一定能分配 4 GiB。
- `bytes.size()` 始终是页大小的整数倍；零页与没有声明 memory 是不同状态。
- 每个模块实例拥有独立 memory；同一实例的后续调用看到之前的写入。没有 memory 的模块不能执行 memory 指令。
- 当前 `ParseWasm` 返回模块、`RunWasmCommands` 又将其放入 `vector`，模块对象可能移动。JIT 若嵌入实例地址，应将 `LinearMemory` 单独分配，保证其地址在生成代码的生命周期内稳定。
- **不要把 `bytes.data()` 永久嵌入 JIT 代码**：`grow` 可能导致 `vector` 重新分配。每次访问都从稳定的 `LinearMemory` 获取最新地址和长度；也不能跨越可能执行 `grow` 的函数调用缓存旧地址。
- 第一个版本可用 `vector<uint8_t>`；这是教学实现，不代表必须复制 WAMR 的 `mmap`、guard page 或堆分配策略。

## 5. 解析与实例化

### 5.1 Memory section

解析 limits 的标志、`min` 和可选 `max`，而不是无条件只读 `min`。校验数量、标志、页数范围和 section 边界，再提供给构建阶段。若暂不支持 import section，应显式检测并拒绝相关导入，不能跳过后假定模块不存在导入 memory。

### 5.2 Data section

按照 segment 标志解析对应格式。第一阶段至少支持本章使用的 active segment、memory 0 和 `i32.const` offset；不支持的 passive segment、其他 memory index 或初始化表达式应明确报错，不能按 active segment 格式误读。

建议 `BuildJITModule` 调整为可以返回错误的流程：

1. 解析并校验模块，初始化 globals。
2. 如果声明了 memory，按最小页数分配并清零。
3. 按文件顺序计算并应用 active data segments；重叠时后面的 segment 覆盖前面的字节。
4. 编译函数和建立导出表；任一失败都不能留下可执行的部分成功模块。

segment 的目标范围必须在复制前检查；`offset` 按 i32 位模式解释为无符号地址。越界是**实例化失败**，不是之后调用某个函数时才产生的 trap。长度为零时也要检查起始偏移是否超过内存末尾。

## 6. 指令解码与执行

### 6.1 Load / Store

在 `Instruction` 中单独保存 `align` 和 `offset`。两者以 `u32 LEB128` 解码；校验对齐立即数是否合法，但普通 load/store 的对齐值只是提示，未对齐的有效访问不能因此 trap。

推荐的访问检查逻辑如下：

```text
effective = uint64(uint32(wasm_address)) + uint64(offset)
size = 当前 memory 字节数
if effective > size or access_width > size - effective:
    trap MemoryOutOfBounds
host_address = current_memory_base + effective
```

必须先做宽位计算，不能让 `address + offset` 在 32 位回绕。检查通过后才形成并使用宿主地址；`store` 越界时不得部分写入。Wasm 内存按小端序解释；读取窄整数时分别执行有符号扩展或无符号扩展，窄 store 只保存低位。使用可处理非对齐访问的机器指令或安全的字节操作；不要在 C++ 中通过不对齐的类型指针解引用。

操作数栈效果：

| 指令 | 输入 | 输出 | 栈深变化 |
| --- | --- | --- | --- |
| `load` | address | value | 0 |
| `store` | address, value（value 在栈顶） | 无 | -2 |
| `memory.size` | 无 | 当前页数 | +1 |
| `memory.grow` | 增长页数 | 旧页数或 `-1` | 0 |

生成 i32 结果时要保留正确的 32 位位模式，并与现有 64 位槽位约定一致。优先覆盖测试涉及的 `i32.load`、`i32.load8_s/u`、`i32.store`、`i32.store8/16`，再补齐其他整数宽度；`OPCode.hpp` 中已有枚举并不代表实现已经支持相应指令。浮点访问需要与整个项目的浮点类型、常量及调用约定一起设计，不应仅增加 opcode 分支就宣称支持。

### 6.2 `memory.size` / `memory.grow`

解码并校验 memory index；本阶段只支持索引 0。

`memory.grow(delta)` 的 `delta` 按无符号 i32 页数解释：

```text
old = 当前页数
if delta > max_pages - old:
    return i32(-1)
if 无法将缓冲区增长到 (old + delta) * 65536 字节:
    return i32(-1)          // 原页数和内容保持不变
清零新增部分
return i32(old)
```

`delta = 0` 返回当前页数；增长失败返回 `-1`，**不是 trap**。实际实现也要防止宿主 `size_t` 转换溢出，并处理分配失败；不得让 C++ 异常穿过 JIT 机器码边界。

建议先通过 C++ helper 实现 grow，由 JIT 调用。helper 可采用 `uint32_t GrowMemory(LinearMemory *memory, uint32_t delta)`，失败返回 `0xffffffff` 位模式；它与 JIT 函数入口不是同一种签名。调用流程：

1. 从操作数栈取出无符号 i32 的 `delta`，保存当前 JIT 的 locals 指针 `x0`、返回地址 `x30` 以及调用后仍需要的其他调用者保存寄存器；保存区也要保持 `sp` 16 字节对齐。
2. 按 AArch64 ABI 将稳定的 `LinearMemory` 指针放入 `x0`、`delta` 放入 `w1`，调用 helper；不要跨调用缓存旧缓冲区基址或长度。
3. helper 处理超限、宿主大小限制和分配失败，保持失败时原内容不变；不得让 C++ 异常穿过 JIT 机器码边界。
4. 先暂存 `w0` 中的返回位模式，再恢复调用方寄存器，将零扩展后的 32 位结果写回原操作数槽位，栈深度不变。后续 memory 访问重新获取基址和长度。

### 6.3 Trap

增加 `TrapCode::MemoryOutOfBounds`，并把测试文本 `out of bounds memory access` 映射到该代码。生成代码先进行边界检查，再复用已有的显式 `BRK` trap 路径；不要把所有宿主 `SIGSEGV` 都当成 Wasm 越界，否则会掩盖运行时自身错误。

## 7. Sample：初始化、访问和增长

下例是独立的 `.wast` 测试样例，可用 `wast2json` 转换并执行；实际验收仍应运行完整章节用例及回归测试。

```wat
(module
  (memory 1 2)
  (data (i32.const 8) "Hi")

  (func (export "read8") (param i32) (result i32)
    (i32.load8_u (local.get 0)))
  (func (export "read_offset") (param i32) (result i32)
    (i32.load8_u offset=16 (local.get 0)))
  (func (export "write32") (param i32 i32)
    (i32.store (local.get 0) (local.get 1)))
  (func (export "read32") (param i32) (result i32)
    (i32.load (local.get 0)))
  (func (export "size") (result i32)
    (memory.size))
  (func (export "grow") (param i32) (result i32)
    (memory.grow (local.get 0)))
)

(assert_return (invoke "read8" (i32.const 8)) (i32.const 72))
(assert_return (invoke "read8" (i32.const 10)) (i32.const 0))
(assert_return (invoke "write32" (i32.const 65532) (i32.const 42)))
(assert_return (invoke "read32" (i32.const 65532)) (i32.const 42))
(assert_trap (invoke "write32" (i32.const 65533) (i32.const 7))
  "out of bounds memory access")
(assert_trap (invoke "read_offset" (i32.const -8))
  "out of bounds memory access")
(assert_return (invoke "grow" (i32.const 1)) (i32.const 1))
(assert_return (invoke "size") (i32.const 2))
(assert_return (invoke "read32" (i32.const 65532)) (i32.const 42))
(assert_return (invoke "read8" (i32.const 65536)) (i32.const 0))
(assert_return (invoke "grow" (i32.const 1)) (i32.const -1))
(assert_return (invoke "size") (i32.const 2))
```

其中 `read_offset(-8)` 的有效地址是 `0xfffffff8 + 16`，不能按 32 位回绕到地址 8；增长前的 `write32(65533)` 跨越页末，必须整体 trap。

## 8. 实施顺序与验收

1. **解析和实例化**：先完成 limits、active data segment、错误传播；直接检查实例化后的字节内容、初始清零、非零 offset、重叠覆盖和非法输入失败。此阶段不要求整组 [data.wast](./data.wast) 通过，因为其断言依赖 `i32.load8_u`。
2. **最小读取链路**：完成 `i32.load8_u` 的 memarg 解码、运行时边界检查和结果写回，再运行整组 [data.wast](./data.wast)，验证 data 初始化与 JIT 读取衔接正确。
3. **load/store 和 trap**：实现其余本章所需 load/store，覆盖最后合法位置、跨边界、非零 offset、未对齐访问、符号扩展和越界写入不改变内容。
4. **size/grow**：覆盖 `grow(0)`、有无声明最大值、超限/分配失败、原数据保留、新页清零，以及增长后重新读取基址。增加两个实例互不影响和模块移动后仍可使用的测试。
5. **补齐依赖并执行全部章节用例**：[load.wast](./load.wast) 和 [grow.wast](./grow.wast) 都依赖 `i32.ne`、`i32.clz`、`i32.le_s` 等非 memory 指令；grow 的清零检查还依赖 `i32.ge_u`，这些依赖现已实现。同时验证分支值传递、条件分支、返回、直接调用，以及 grow 用例中的间接调用；不能仅凭 memory 分支完成就认为全部通过。有状态断言必须在同一实例上按原始顺序运行。保留原始五个模块、78 条断言，并执行新增的 store/grow 回归模块。
6. **接入测试和 CI**：分别注册并运行 [data.wast](./data.wast)、[load.wast](./load.wast)、[store.wast](./store.wast)、[grow.wast](./grow.wast)，并回归 Chapter02–10。扩展 [run_arm64_test.sh](../run_arm64_test.sh)、[CMakeLists.txt](../CMakeLists.txt) 和 [CI](../.github/workflows/main.yml)；当前默认章节映射、CTest 注册和 CI 到 Chapter10 为止。脚本的 `all` 模式也应覆盖 Chapter11 四组，而不只是为本章映射一个默认输入。

已有脚本支持显式指定 Chapter11 输入及 `BUILD_DIR`，从仓库根目录执行以下命令可用于实现后的单组验证：

```sh
BUILD_DIR="$PWD/build/chapter11-data-arm64-test" ./run_arm64_test.sh Chapter11 data.wast
BUILD_DIR="$PWD/build/chapter11-load-arm64-test" ./run_arm64_test.sh Chapter11 load.wast
BUILD_DIR="$PWD/build/chapter11-store-arm64-test" ./run_arm64_test.sh Chapter11 store.wast
BUILD_DIR="$PWD/build/chapter11-grow-arm64-test" ./run_arm64_test.sh Chapter11 grow.wast
```

四组必须使用独立构建目录。当前脚本仅按章节生成默认目录，输出同名的 JSON、Wasm 和可执行文件；直接并行运行同一章节的不同输入会互相覆盖。CTest 应显式传入独立 `BUILD_DIR`，例如在现有 `BUILD_TESTING` 分支中加入以下注册方案（尚未接入）：

```cmake
foreach(suite IN ITEMS data load store grow)
    add_test(
        NAME chapter11_${suite}_arm64_gtest
        COMMAND ${CMAKE_COMMAND} -E env
            "BUILD_DIR=${CMAKE_BINARY_DIR}/chapter11-${suite}-arm64-test"
            bash "${CMAKE_SOURCE_DIR}/run_arm64_test.sh" Chapter11 "${suite}.wast"
    )
    set_tests_properties(chapter11_${suite}_arm64_gtest PROPERTIES
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
endforeach()
```

CI 在完成 CMake 配置后应运行全部四个测试，并要求全部通过；独立目录允许用并行运行验证隔离：

```sh
ctest --test-dir build --output-on-failure -j 4 \
  -R '^chapter11_(data|load|store|grow)_arm64_gtest$'
```

脚本需要 AArch64 交叉编译器、QEMU、`wast2json` 和 GoogleTest 源码；在实现及 CTest 注册完成前，上述命令不能作为已经通过章节验收的证据。验收时还应确认 CTest 确实发现四个测试，避免未注册用例造成空跑。

## 9. 参考资料

- [Chapter11 任务说明](https://github.com/Schleifner/Tiny-Wasm-Compiler-Learn/tree/main/Chapter11)
- [WAMR 内存模型与内存使用](https://github.com/bytecodealliance/wasm-micro-runtime/blob/main/doc/memory_tune.md)
- [WAMR `WASMMemoryInstance`](https://github.com/bytecodealliance/wasm-micro-runtime/blob/main/core/iwasm/interpreter/wasm_runtime.h)
- [WebAssembly Core Specification：执行指令](https://webassembly.github.io/spec/core/exec/instructions.html)