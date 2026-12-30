# Wasm JIT 中的线程栈与 Guard Page

本文以 **Linux + AArch64 + Wasm JIT** 为主线，结合本项目的实现，说明操作系统如何为线程分配栈，以及 guard page 的作用。

## 1. 整体图景

运行一个 Wasm 函数时，可能同时涉及几种不同的“栈”和内存：

```text
进程虚拟地址空间
│
├── 线程 A 的原生栈       ← CPU 的 SP 寄存器指向这里
├── 线程 B 的原生栈
├── Wasm linear memory   ← Wasm load/store 访问的内存
├── JIT 机器代码区       ← 编译后的 CPU 指令
└── 堆、共享库等
```

关键区别：

| 概念 | 用途 | 一定是独立物理栈吗？ |
|---|---|---|
| 原生线程栈 | 保存函数调用现场、局部数据等 | 每个线程通常有独立的虚拟地址范围 |
| Wasm 操作数栈 | Wasm 指令的抽象执行模型 | 不一定；JIT 可以用寄存器或原生栈实现 |
| Wasm 调用栈 | Wasm 函数调用的抽象模型 | 不一定；JIT 可以使用原生调用栈 |
| Wasm 线性内存 | Wasm 程序可通过 `load/store` 访问的字节数组 | 不等同于原生线程栈 |

特别注意：C/C++ 编译为 Wasm 时，编译器可能在线性内存里维护一个供源语言使用的栈。这与引擎内部实现 Wasm 调用时使用的原生栈是两回事。

## 2. 操作系统如何为每个线程分配栈？

### 2.1 独立栈区，共享地址空间

同一进程内的线程共享虚拟地址空间，但每个线程通常有自己的：

- 原生栈地址范围；
- 寄存器上下文，包括栈指针 SP；
- 线程局部存储等状态。

创建线程时，以 Linux 的 `pthread_create` 为例，通常可以概括为：

1. 线程库根据默认属性或 `pthread_attr_t` 确定栈大小。
2. 在线程所属进程的虚拟地址空间中准备一块栈区域，通常通过内存映射实现。
3. 配置保护区域，如不可访问的 guard page。
4. 通过内核线程创建机制启动新线程，设置其初始栈指针。
5. 线程执行函数调用时，通过 SP 使用自己的栈。

准确地说，不是“内核单独为每个 pthread 自动分配全部用户栈”：Linux 上用户态线程库和内核协作，具体实现依平台而异。

### 2.2 虚拟地址空间不等于立即占用同量物理内存

假设线程栈的虚拟地址范围是 8 MiB：

- 这不意味着创建线程时立即使用 8 MiB 物理内存。
- 内核通常按需提供物理页面。
- 但虚拟地址空间、页表和实际触及的页面仍有成本，因此大量线程不能视为免费。

### 2.3 栈增长方向

在常见的 x86-64 和 AArch64 环境中，栈通常向低地址增长：

```text
高地址
┌─────────────────────┐
│ 栈初始位置附近       │
│ 已使用栈            │
│         ↓           │
│ 当前 SP             │
│ 可用栈空间          │
├─────────────────────┤
│ guard page          │  不允许访问
└─────────────────────┘
低地址
```

增长方向由体系结构和 ABI 决定，并非所有平台都必须如此。

### 2.4 栈大小由什么决定？

在 Linux 的 NPTL 实现中，新 pthread 的默认栈大小通常与程序启动时的 `RLIMIT_STACK` 软限制有关。也可以通过 `pthread_attr_setstacksize` 为新线程指定。

主线程的初始栈与后续 pthread 栈的创建方式不同，不能简单地认为它们完全一样。详细规则见 [`pthread_create(3)`](https://man7.org/linux/man-pages/man3/pthread_create.3.html)。

可以查看当前 shell 的栈限制和内存映射：

```bash
ulimit -s
getconf PAGESIZE
grep '\[stack\]' /proc/$$/maps
```

其中 `[stack]` 通常显示主线程栈的映射；不要依赖 `/proc/<pid>/maps` 为每个 pthread 栈都标注 `[stack]`。

## 3. Guard page 是什么？

Guard page（保护页）是一段被设置为不可访问的虚拟内存页。更准确地说，它也可以是一段包含多个页面的 guard region。

对于 Linux pthread 栈：

```text
可访问的线程栈
──────────────
不可读、不可写的 guard region
──────────────
其他地址区域
```

当程序真的读写到 guard page 时：

1. CPU 的内存管理单元发现访问权限不允许；
2. 产生硬件异常，进入内核；
3. Linux 通常向进程发送 `SIGSEGV`；
4. 如果没有合适的处理机制，进程通常终止。

一个重要细节：仅仅把 SP 减到 guard page 以下，不一定立刻产生异常；真正访问受保护地址时才会触发。

### 3.1 Guard page 不是万能保护

如果一个很大的栈分配直接“跳过”了 guard page，之后才访问更低地址，可能没有触及该保护页。这类问题通常需要结合：

- 栈大小检查；
- 逐页 stack probing；
- 足够的保护区；
- 编译器和 ABI 的相关约束。

因此，不能简单地说“有一个 guard page 就能检测所有栈溢出”。

### 3.2 Linux pthread 的细节

[`pthread_attr_setguardsize(3)`](https://man7.org/linux/man-pages/man3/pthread_attr_setguardsize.3.html) 指出：

- 默认 guard 大小通常为一个系统页；
- 可以设置 guard 大小，系统按页处理；
- 如果程序通过 `pthread_attr_setstack` 自行提供栈，线程库会忽略 guard-size 属性，由应用负责保护。

这里的系统页常见为 4 KiB，但并非固定值；它与 Wasm 的页不是一回事。

## 4. 与 Wasm、JIT 的关系

### 4.1 Wasm 是栈机器，但 JIT 不一定真的用独立栈

例如：

```wasm
i32.const 10
i32.const 20
i32.add
```

抽象执行过程是：

```text
[] → [10] → [10, 20] → [30]
```

这描述的是 Wasm 的语义，不是强制要求运行时为每个值分配独立的物理栈空间。JIT 可以将值放在寄存器、原生栈槽或其他位置。

在本项目中，[`ControlContext::stack_depth`](../com/data_types.hpp) 和编译过程中维护的 `stack_depth`，是用于描述和跟踪操作数栈深度的编译期状态；它们不是操作系统线程栈的大小。

而 [`EmitJITCall`](../com/wasm_helper.hpp) 会生成操作原生 SP 的指令，为调用准备参数和局部变量。因此，在这条实现路径中，Wasm 函数调用会消耗当前线程的原生栈空间。

### 4.2 栈 guard 和线性内存 guard 不同

Wasm 线性内存是可增长的字节数组。Wasm 程序通过偏移量访问它：

```text
Wasm 地址 offset
       │
       ▼
检查 [offset, offset + 访问宽度) 是否在线性内存内
       │
       ├── 是：执行访问
       └── 否：产生 Wasm 越界 trap
```

项目中的 [`LinearMemory`](../com/data_types.hpp) 使用 `std::vector<uint8_t>` 保存字节，并通过 `base`、`byte_size` 暴露当前边界。[`EmitMemoryAddress`](../com/wasm_helper.hpp) 生成显式边界检查，越界时生成 `MemoryOutOfBounds` trap。

因此，不能仅凭项目中存在 guard page 的概念，就认为当前线性内存越界是靠 guard page 检测的。

一些成熟运行时会利用虚拟地址预留和线性内存附近的 guard region，将部分越界检查转化为页面故障；是否可行取决于地址计算、预留范围及运行时配置。参见 [Wasmtime 安全文档](https://docs.wasmtime.dev/security.html)。

| 保护对象 | 目的 | 出错例子 |
|---|---|---|
| 原生线程栈 guard | 防止栈继续越过边界 | 递归过深 |
| Wasm 线性内存 guard | 辅助检测线性内存越界 | `load/store` 地址越界 |
| 显式栈限制检查 | 在耗尽原生栈之前主动报告 | JIT 函数进入时检查剩余栈空间 |

### 4.3 Wasm 页与操作系统页

项目中的 [`Wasm_Page_Size`](../com/data_types.hpp) 是 64 KiB，用于 Wasm 线性内存的计量和增长。

操作系统页是内存映射和权限保护的基本单位，大小由系统决定。两者名称都叫“页”，但属于不同层次。

## 5. JIT 为什么通常还需要显式栈检查？

理想情况下，Wasm 递归过深时，运行时希望报告一个可控的栈耗尽错误，而不是直接让宿主进程收到无法恢复的 `SIGSEGV`。

一种常见思路是在进入 JIT 函数或分配栈帧前检查：

```text
如果预计使用后的 SP 超过安全栈边界：
    报告栈耗尽
否则：
    继续执行
```

实际实现需要考虑宿主调用、信号处理预留空间、栈增长方向、整数溢出和调用路径等细节。

例如，Wasmtime 文档说明它使用显式栈检查，同时保留原生栈 guard page 作为最后一道防线；在其设计中，触及该原生栈 guard page 本身并不是正常的 Wasm 栈溢出处理路径。

本项目虽然定义了 [`TrapCode::StackOverflow`](../com/data_types.hpp)，但定义枚举值本身不代表已经完成栈溢出检测。

## 6. 拓展阅读

1. [Linux `pthread_create(3)`](https://man7.org/linux/man-pages/man3/pthread_create.3.html)：线程创建及默认栈大小。
2. [Linux `pthread_attr_setguardsize(3)`](https://man7.org/linux/man-pages/man3/pthread_attr_setguardsize.3.html)：pthread guard area 的语义和注意事项。
3. [Linux `mmap(2)`](https://man7.org/linux/man-pages/man2/mmap.2.html) / [`mprotect(2)`](https://man7.org/linux/man-pages/man2/mprotect.2.html)：虚拟内存映射与页面权限。
4. [Linux `sigaltstack(2)`](https://man7.org/linux/man-pages/man2/sigaltstack.2.html)：为什么处理栈耗尽信号时可能需要备用信号栈。
5. [WebAssembly Core Specification](https://webassembly.github.io/spec/core/)：Wasm 栈、执行语义和线性内存。
6. [Wasmtime Security](https://docs.wasmtime.dev/security.html)：真实 Wasm 运行时如何组合边界检查、guard region 和栈检查。