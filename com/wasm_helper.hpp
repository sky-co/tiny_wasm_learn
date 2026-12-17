#include <csetjmp>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <signal.h>
#include <string>
#include <ucontext.h>
#include <unordered_map>
#include <vector>

#include "byte_reader.hpp"
#include "data_types.hpp"
#include "json_helper.hpp"

sigjmp_buf *g_wasm_trap_env = nullptr;
CompiledModule *g_active_module = nullptr;

inline void RaiseTrap(TrapCode code) {
    if (g_wasm_trap_env != nullptr) {
        siglongjmp(*g_wasm_trap_env, static_cast<int>(code)); // NOLINT(cert-err52-cpp)
    }
    std::abort();
}

inline void WasmTrapSignalHandler(int signal, siginfo_t *info, void *context) {
    if (signal != SIGTRAP || info == nullptr || info->si_code != TRAP_BRKPT || g_wasm_trap_env == nullptr) {
        std::abort();
    }
    const auto *const machine_context = static_cast<const ucontext_t *>(context);
    siglongjmp(*g_wasm_trap_env, static_cast<int>(machine_context->uc_mcontext.regs[0]));
}

inline bool InstallWasmTrapSignalHandler(struct sigaction &previous_action) {
    struct sigaction action {};
    action.sa_sigaction = WasmTrapSignalHandler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTRAP, &action, &previous_action) != 0) {
        std::cerr << "failed to install SIGTRAP handler" << '\n';
        return false;
    }
    return true;
}

inline uint64_t WasmCallHelper(uint64_t func_index, const uint64_t *stack_top, uint64_t arg_count) {
    if (g_active_module == nullptr || func_index >= g_active_module->entries.size()) {
        std::cout << "invalid call target index " << func_index << '\n';
        std::abort();
    }
    const JitFunc &callee = g_active_module->entries[func_index];
    if (callee.entry == nullptr) {
        std::cout << "call target has no jit entry " << func_index << '\n';
        std::abort();
    }
    if (arg_count != callee.params.size()) {
        std::cout << "call arity mismatch target " << func_index << " expected " << callee.params.size() << " got " << arg_count << '\n';
        std::abort();
    }

    const uint32_t slot_count = (callee.slot_count == 0U) ? 1U : callee.slot_count;
    // slots: [arg0, arg1, ..., local0, local1, ...]
    std::vector<uint64_t> slots(slot_count, 0U);
    const uint8_t *const stack_bytes = reinterpret_cast<const uint8_t *>(stack_top); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    for (size_t i = 0; i < arg_count; ++i) {
        const size_t reversed = static_cast<size_t>(arg_count - 1U - i);
        const uint64_t *const arg_ptr =
            reinterpret_cast<const uint64_t *>(stack_bytes + (reversed * Slot_Size)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        slots[i] = *arg_ptr;
    }
    return callee.entry(slots.data());
}

inline uint64_t WasmCallIndirectHelper(uint64_t arg_count, uint64_t tbl_idx, const uint64_t *stack_top) {
    if (g_active_module == nullptr) {
        std::cout << "Null pointer for active module " << '\n';
        std::abort();
    }

    if (tbl_idx >= g_active_module->elements.size()) {
        RaiseTrap(TrapCode::TableOutOfBounds);
    }

    const uint64_t fun_index = g_active_module->elements[tbl_idx];
    if (fun_index >= g_active_module->functions.size() || fun_index >= g_active_module->entries.size()) {
        std::cout << "invalid table function index " << fun_index << '\n';
        RaiseTrap(TrapCode::TableOutOfBounds);
    }

    const CompiledFunctions &target_func = g_active_module->functions[fun_index];
    for (const CompiledFunctions &func : g_active_module->functions) {
        // check the function type mismatch with function signature
        if (target_func.params != func.params || target_func.results != func.results) {
            RaiseTrap(TrapCode::TypeMismatch);
        }
        break;
    }

    const JitFunc &callee = g_active_module->entries[fun_index];
    if (callee.entry == nullptr) {
        std::cout << "call target has no jit entry " << fun_index << '\n';
        std::abort();
    }
    if (arg_count != callee.params.size()) {
        std::cout << "call arity mismatch target " << fun_index << " expected " << callee.params.size() << " got " << arg_count << '\n';
        std::abort();
    }

    const uint32_t slot_count = (callee.slot_count == 0U) ? 1U : callee.slot_count;
    std::vector<uint64_t> slots(slot_count, 0U);
    const uint8_t *const stack_bytes = reinterpret_cast<const uint8_t *>(stack_top); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    for (size_t i = 0; i < arg_count; ++i) {
        const size_t reversed = static_cast<size_t>(arg_count - 1U - i);
        const uint64_t *const arg_ptr =
            reinterpret_cast<const uint64_t *>(stack_bytes + (reversed * Slot_Size)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        slots[i] = *arg_ptr;
    }
    return callee.entry(slots.data());
}

inline uint64_t WasmGlobalGetHelper(uint64_t global_index) {
    if (g_active_module == nullptr || global_index >= g_active_module->globals.size()) {
        std::cout << "invalid global index " << global_index << '\n';
        std::abort();
    }
    return g_active_module->globals[global_index];
}

inline void WasmGlobalSetHelper(uint64_t global_index, uint64_t value) {
    if (g_active_module == nullptr || global_index >= g_active_module->globals.size()) {
        std::cout << "invalid global index " << global_index << '\n';
        std::abort();
    }
    g_active_module->globals[global_index] = value;
}

inline int ExpectedTrapCode(const Function &test) {
    if (test.text == "integer divide by zero") {
        return static_cast<int>(TrapCode::IntegerDivideByZero);
    }
    if (test.text == "integer overflow") {
        return static_cast<int>(TrapCode::IntegerOverflow);
    }
    return static_cast<int>(TrapCode::None);
}

inline void PrintCommands(const Commands &cmd) {
    for (const Module &module : cmd.ls) {
        std::cout << "module " << module.file_name << " asserts " << module.fun.size() << '\n';
        for (const Function &function : module.fun) {
            std::cout << "  " << function.act.field << " args";
            for (const Argument &arg : function.act.args) {
                std::cout << ' ' << arg.type << ':' << arg.value;
            }
            std::cout << " expected";
            for (const Argument &expected : function.exp.args) {
                std::cout << ' ' << expected.type << ':' << expected.value;
            }
            std::cout << '\n';
        }
    }
}

inline void AppendByte(std::vector<uint8_t> &out, uint8_t value) {
    out.push_back(value);
}

inline void AppendWord(std::vector<uint8_t> &out, uint32_t word) {
    AppendByte(out, static_cast<uint8_t>(word & 0xFFU));
    AppendByte(out, static_cast<uint8_t>((word >> 8U) & 0xFFU));
    AppendByte(out, static_cast<uint8_t>((word >> 16U) & 0xFFU));
    AppendByte(out, static_cast<uint8_t>((word >> 24U) & 0xFFU));
}

inline void EmitLoadLocal(std::vector<uint8_t> &out, uint32_t index) {
    AppendWord(out, 0xF9400001U | (index << 10U)); // ldr  x1, [x0， #index * 8]
}

inline void EmitStoreLocal(std::vector<uint8_t> &out, uint32_t index) {
    AppendWord(out, 0xF9000001U | (index << 10U)); // str  x1, [x0， #index * 8]
}

inline void EmitMovXImm(std::vector<uint8_t> &out, uint32_t reg, uint64_t imm) {
    bool first = true;
    for (uint32_t hw = 0; hw < 4U; ++hw) {
        const uint32_t chunk = static_cast<uint32_t>(imm & 0xFFFFU);
        if (chunk == 0U && !first) {
            imm >>= 16U;
            continue;
        }
        const uint32_t base = first ? 0xD2800000U : 0xF2800000U;
        AppendWord(out, base | (hw << 21U) | (chunk << 5U) | reg);

        imm >>= 16U; // Get next 16 bits in high part
        first = false;
        if (imm == 0U) {
            break;
        }
    }
}

inline int64_t GetImmediate(size_t branch_pos, size_t target_pos) {
    const int64_t delta = static_cast<int64_t>(target_pos) - static_cast<int64_t>(branch_pos);
    const int64_t imm = delta / 4;
    return imm;
}

// Overwrite the original placeholder instruction at branch_pos
// Replace the original 4-byte content with the new word.
inline void PatchPlaceHolder(std::vector<uint8_t> &out, size_t branch_pos, uint32_t word) {
    for (size_t byte_index = 0U; byte_index < 4U; ++byte_index) {
        out[branch_pos + byte_index] = static_cast<uint8_t>(word >> (byte_index * 8U));
    }
}

inline uint32_t GetCBZInstruction(uint32_t reg, bool is64bit) {
    return (is64bit ? vb::CBZ_OPCODE_64BIT : vb::CBZ_OPCODE_32BIT) | reg;
}

inline bool PatchInstruction(std::vector<uint8_t> &out, size_t branch_pos, size_t target_pos, uint32_t opcode, uint32_t immediate_mask,
                             uint32_t immediate_shift) {
    const uint32_t imm = static_cast<uint32_t>(GetImmediate(branch_pos, target_pos)) & immediate_mask;
    const uint32_t word = opcode | (imm << immediate_shift);
    PatchPlaceHolder(out, branch_pos, word);
    return true;
}

inline bool PatchCBZW1(std::vector<uint8_t> &out, size_t branch_pos, size_t target_pos) {
    return PatchInstruction(out, branch_pos, target_pos, GetCBZInstruction(1U, false), 0x7FFFFU, 5U);
}

inline bool PatchB(std::vector<uint8_t> &out, size_t branch_pos, size_t target_pos) {
    return PatchInstruction(out, branch_pos, target_pos, vb::BRANCH_OPCODE, 0x3FFFFFFU, 0U);
}

inline size_t EmitBranchNotEqual(std::vector<uint8_t> &out) {
    const size_t branch_pos = out.size();
    AppendWord(out, vb::BNE_OPCODE); // b.ne
    return branch_pos;
}

inline void PatchBranchNotEqual(std::vector<uint8_t> &out, size_t branch_pos, size_t target_pos) {
    PatchInstruction(out, branch_pos, target_pos, vb::BNE_OPCODE, 0x7FFFFU, 5U);
}

inline uint32_t GetCompareZeroInstruction(uint32_t reg, bool is64bit) {
    const uint32_t opcode = is64bit ? vb::CMP_REG_ZERO_OPCODE_64BIT : vb::CMP_REG_ZERO_OPCODE_32BIT;
    return (opcode | (reg << 5U));
}

inline void EmitCompareZero(std::vector<uint8_t> &out, uint32_t reg, bool is64bit) {
    AppendWord(out, GetCompareZeroInstruction(reg, is64bit));
}

inline void EmitCompareRegisters(std::vector<uint8_t> &out, uint32_t lhs, uint32_t rhs, bool is64bit) {
    const uint32_t opcode = is64bit ? vb::CMP_REG_OPCODE_64BIT : vb::CMP_REG_OPCODE_32BIT;
    AppendWord(out, opcode | (rhs << 16U) | (lhs << 5U));
}

inline void EmitTrapInstruction(std::vector<uint8_t> &out, TrapCode code) {
    EmitMovXImm(out, 0U, static_cast<uint64_t>(code)); // mov x0, #trap_code
    AppendWord(out, vb::TRAP_OPCODE);                  // brk #0; the signal handler reads the trap code from x0
}

inline void PushStack(std::vector<uint8_t> &out) {
    AppendWord(out, 0xD10043FFU); // sub  sp, sp, #0x10
    AppendWord(out, 0xF90003E1U); // str  x1, [sp]
}

inline void CallHelperFun(std::vector<uint8_t> &out, uint64_t fun_addr) {
    // Load the address of the helper function into x16
    EmitMovXImm(out, 16U, fun_addr);

    // Save LR（x30） because blr overwrites x30 and this JIT function still needs it on final ret.
    AppendWord(out, 0xD10043FFU); // sub sp, sp, #0x10
    AppendWord(out, 0xF90003FEU); // str x30, [sp]

    // Enter helper function for given operation
    AppendWord(out, 0xD63F0200U); // blr x16

    // Restore LR（x30） after returning from the helper function
    AppendWord(out, 0xF94003FEU); // ldr x30, [sp]
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10
}

inline void EmitLocalGet(std::vector<uint8_t> &out, uint32_t index) {
    EmitLoadLocal(out, index);
    PushStack(out);
}

inline void EmitGlobalGet(std::vector<uint8_t> &out, uint32_t index) {
    // Save x0 (locals base pointer) across helper call.
    AppendWord(out, 0xD10043FFU); // sub sp, sp, #0x10
    AppendWord(out, 0xF90003E0U); // str x0, [sp]

    EmitMovXImm(out, 0U, index);
    CallHelperFun(out, reinterpret_cast<uint64_t>(&WasmGlobalGetHelper)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    AppendWord(out, 0xAA0003E1U);                                         // mov x1, x0

    // Restore x0 (locals base pointer) after helper call.
    AppendWord(out, 0xF94003E0U); // ldr x0, [sp]
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10

    PushStack(out);
}

inline void EmitLocalTee(std::vector<uint8_t> &out, uint32_t index) {
    AppendWord(out, 0xF94003E1U); // ldr x1, [sp]
    EmitStoreLocal(out, index);   // store x1 into the local variable at the given index
}

inline void EmitLocalSet(std::vector<uint8_t> &out, uint32_t index) {
    EmitLocalTee(out, index);
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10
}

inline void EmitGlobalSet(std::vector<uint8_t> &out, uint32_t index) {
    AppendWord(out, 0xF94003E1U); // ldr x1, [sp]
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10

    // Save x0 (locals base pointer) across helper call.
    AppendWord(out, 0xD10043FFU); // sub sp, sp, #0x10
    AppendWord(out, 0xF90003E0U); // str x0, [sp]

    EmitMovXImm(out, 0U, index);
    CallHelperFun(out, reinterpret_cast<uint64_t>(&WasmGlobalSetHelper)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)

    // Restore x0 (locals base pointer) after helper call.
    AppendWord(out, 0xF94003E0U); // ldr x0, [sp]
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10
}

inline void LoadStack(std::vector<uint8_t> &out) {
    AppendWord(out, 0xF94003E2U); // ldr x2, [sp]
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10 -> pop stack
    AppendWord(out, 0xF94003E1U); // ldr x1, [sp]
}

inline void EmitAdd(std::vector<uint8_t> &out, vb::OPCode op) {
    LoadStack(out);

    if (op == vb::OPCode::I32_ADD) {
        // add w1, w1, w2
        AppendWord(out, 0x0B020021U);
    } else if (op == vb::OPCode::I64_ADD) {
        // add x1, x1, x2
        AppendWord(out, 0x8B020021U);
    }

    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]）
    AppendWord(out, 0xF90003E1U);
}

inline void EmitSub(std::vector<uint8_t> &out, vb::OPCode op) {
    LoadStack(out);

    if (op == vb::OPCode::I32_SUB) {
        // sub w1, w1, w2
        AppendWord(out, 0x4B020021U);
    } else if (op == vb::OPCode::I64_SUB) {
        // sub x1, x1, x2
        AppendWord(out, 0xCB020021U);
    }

    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]）
    AppendWord(out, 0xF90003E1U);
}

inline void EmitMul(std::vector<uint8_t> &out, vb::OPCode op) {
    LoadStack(out);

    // mul w1, w1, w2
    if (op == vb::OPCode::I32_MUL) {
        // mul w1, w1, w2
        AppendWord(out, 0x1B027C21U);
    } else if (op == vb::OPCode::I64_MUL) {
        // mul x1, x1, x2
        AppendWord(out, 0x9B027C21U);
    }

    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]）
    // 写入 w1 同时将 x1 高 32 位清零
    AppendWord(out, 0xF90003E1U);
}

inline void EmitDiv(std::vector<uint8_t> &out, vb::OPCode op) {
    LoadStack(out);

    const bool is64bit = (op == vb::OPCode::I64_DIV_S || op == vb::OPCode::I64_DIV_U);
    EmitCompareZero(out, 2U, is64bit);
    const size_t nonzero_divisor = EmitBranchNotEqual(out);
    EmitTrapInstruction(out, TrapCode::IntegerDivideByZero);
    PatchBranchNotEqual(out, nonzero_divisor, out.size());

    const bool is_signed = (op == vb::OPCode::I32_DIV_S || op == vb::OPCode::I64_DIV_S);
    if (is_signed) {
        EmitMovXImm(out, 3U, is64bit ? 0x8000000000000000ULL : 0x80000000U);
        EmitCompareRegisters(out, 1U, 3U, is64bit);
        const size_t non_minimum = EmitBranchNotEqual(out);

        EmitMovXImm(out, 3U, is64bit ? UINT64_MAX : UINT32_MAX);
        EmitCompareRegisters(out, 2U, 3U, is64bit);
        const size_t non_minus_one = EmitBranchNotEqual(out);

        EmitTrapInstruction(out, TrapCode::IntegerOverflow);
        PatchBranchNotEqual(out, non_minimum, out.size());
        PatchBranchNotEqual(out, non_minus_one, out.size());
    }

    const uint32_t div_opcode = is_signed ? (is64bit ? 0x9AC20C21U : 0x1AC20C21U) : (is64bit ? 0x9AC20821U : 0x1AC20821U);
    AppendWord(out, div_opcode); // 32-bit forms use w registers; 64-bit forms use x registers.
    AppendWord(out, 0xF90003E1U);
}

inline uint32_t GetCSetWord32(const CondCode cc) {
    switch (cc) {
    case CondCode::NE:
        return 0x1A9F07E1U;
    case CondCode::EQ:
        return 0x1A9F17E1U;
    case CondCode::CC:
        return 0x1A9F27E1U;
    case CondCode::CS:
        return 0x1A9F37E1U;
    case CondCode::PL:
        return 0x1A9F47E1U;
    case CondCode::MI:
        return 0x1A9F57E1U;
    case CondCode::VC:
        return 0x1A9F67E1U;
    case CondCode::VS:
        return 0x1A9F77E1U;
    case CondCode::LS:
        return 0x1A9F87E1U;
    case CondCode::HI:
        return 0x1A9F97E1U;
    case CondCode::LT:
        return 0x1A9FA7E1U;
    case CondCode::GE:
        return 0x1A9FB7E1U;
    case CondCode::LE:
        return 0x1A9FC7E1U;
    case CondCode::GT:
        return 0x1A9FD7E1U;
    default:
        UNREACHABLE(0U, "Unsupported Cond Code: " << static_cast<uint16_t>(cc));
    }
}

inline void EmitCondCompareSet(std::vector<uint8_t> &out, vb::OPCode op, const CondCode cc) {
    LoadStack(out);
    if (op == vb::OPCode::I32_LT_S || op == vb::OPCode::I32_GE_S || op == vb::OPCode::I32_LE_U || op == vb::OPCode::I32_EQ ||
        op == vb::OPCode::I32_GT_U) {
        // cmp w1, w2
        AppendWord(out, 0x6B02003FU);
        // cset w1, <cc>
        AppendWord(out, GetCSetWord32(cc));
    } else if (op == vb::OPCode::I64_LE_U || op == vb::OPCode::I64_EQ || op == vb::OPCode::I64_GT_U) {
        // cmp x1, x2
        AppendWord(out, 0xEB02003FU);
        // cset x1, <cc>
        AppendWord(out, GetCSetWord32(cc) | 0x80000000U);
    } else {
        UNREACHABLE(, "Unsupported opcode for cond compare: " << static_cast<unsigned>(op));
    }

    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]） (写回 Wasm 操作数栈)
    AppendWord(out, 0xF90003E1U);
}

inline void EmitLeU(std::vector<uint8_t> &out, vb::OPCode op) {
    EmitCondCompareSet(out, op, CondCode::LS);
}

inline void EmitNe(std::vector<uint8_t> &out, vb::OPCode op) {
    EmitCondCompareSet(out, op, CondCode::NE);
}

inline void EmitEq(std::vector<uint8_t> &out, vb::OPCode op) {
    EmitCondCompareSet(out, op, CondCode::EQ);
}

inline void EmitGtU(std::vector<uint8_t> &out, vb::OPCode op) {
    EmitCondCompareSet(out, op, CondCode::HI);
}

inline void EmitLtS(std::vector<uint8_t> &out, vb::OPCode op) {
    EmitCondCompareSet(out, op, CondCode::LT);
}

inline void EmitGeS(std::vector<uint8_t> &out, vb::OPCode op) {
    EmitCondCompareSet(out, op, CondCode::GE);
}

inline void EmitCtz(std::vector<uint8_t> &out, vb::OPCode op) {
    // Unary operation: replace the top stack value without popping a slot.
    AppendWord(out, 0xF94003E1U);
    if (op == vb::OPCode::I32_CTZ) {
        // rbit w1, w1
        AppendWord(out, 0x5AC00021U);
        // clz w1, w1
        AppendWord(out, 0x5AC01021U);
    } else if (op == vb::OPCode::I64_CTZ) {
        // rbit x1, x1
        AppendWord(out, 0xDAC00021U);
        // clz x1, x1
        AppendWord(out, 0xDAC01021U);
    }
    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]）
    AppendWord(out, 0xF90003E1U);
}

inline void EmitEqz(std::vector<uint8_t> &out, vb::OPCode op) {
    AppendWord(out, 0xF94003E1U); // ldr x1, [sp]
    if (op == vb::OPCode::I32_EQZ) {
        AppendWord(out, 0x7100003FU); // cmp w1, #0
    } else if (op == vb::OPCode::I64_EQZ) {
        AppendWord(out, 0xF100003FU); // cmp x1, #0
    }
    AppendWord(out, 0x1A9F17E1U); // cset w1, eq
    AppendWord(out, 0xF90003E1U); // str x1, [sp]
}

inline size_t EmitIF(std::vector<uint8_t> &out) {
    AppendWord(out, 0xB94003E1U); // ldr w1, [sp]
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10
    const size_t branch_pos = out.size();
    // cbz w1, <else_or_end_if>; imm19 is patched after the else/end target is known.
    AppendWord(out, 0x34000001U); // cbz w1, 0x0
    return branch_pos;
}

inline size_t EmitELSE(std::vector<uint8_t> &out, size_t branch_pos) {
    const size_t jump_to_end_pos = out.size();
    // b <end_if>; imm26 is patched at END when the end_if address is known.
    AppendWord(out, vb::BRANCH_OPCODE); // b 0x0
    if (!PatchCBZW1(out, branch_pos, out.size())) {
        return static_cast<size_t>(-1);
    }
    return jump_to_end_pos;
}

inline void EmitStackCleanup(std::vector<uint8_t> &out, size_t slots) {
    while (slots != 0U) {
        const size_t chunk = slots > Max_Chunk_Size ? Max_Chunk_Size : slots;
        // add sp, sp, #(chunk * Slot_Size) -> MaxSize = Max_Chunk_Size(255) × Slot_Size(16) = 4080
        AppendWord(out, 0x910003FFU | (static_cast<uint32_t>(chunk * Slot_Size) << 10U));
        slots -= chunk;
    }
}

inline void EmitReturn(std::vector<uint8_t> &out, const CompiledFunctions &func, size_t stack_depth) {
    // Empty -> no results
    // Non empty -> load result into x0 before ret(ldr x0, [sp])
    AppendWord(out, func.results.empty() ? 0xAA1F03E0U : 0xF94003E0U);
    EmitStackCleanup(out, stack_depth);
    AppendWord(out, 0xD65F03C0U); // ret
}

inline bool EmitCall(std::vector<uint8_t> &out, const std::vector<CompiledFunctions> &functions, const Instruction &instr, size_t &stack_depth) {
    if (instr.index >= functions.size()) {
        std::cout << "invalid call function index " << instr.index << '\n';
        return false;
    }

    const CompiledFunctions &callee = functions[instr.index];
    const size_t arg_count = callee.params.size();
    const size_t result_count = callee.results.size();

    AppendWord(out, 0x910003E1U); // mov x1, sp -> store stack top address into x1
    // Save x0 (locals base pointer) across helper call.
    AppendWord(out, 0xD10043FFU); // sub sp, sp, #0x10
    AppendWord(out, 0xF90003E0U); // str x0, [sp]

    EmitMovXImm(out, 0U, instr.index);
    EmitMovXImm(out, 2U, arg_count);

    CallHelperFun(out, reinterpret_cast<uint64_t>(&WasmCallHelper)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)

    AppendWord(out, 0xAA0003E3U); // mov x3, x0

    // Restore x0 (locals base pointer) after helper call.
    AppendWord(out, 0xF94003E0U); // ldr x0, [sp]
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10

    EmitStackCleanup(out, arg_count);
    stack_depth -= arg_count;
    if (result_count != 0U) {
        AppendWord(out, 0xAA0303E1U); // mov x1, x3
        PushStack(out);
        ++stack_depth;
    }
    return true;
}

inline bool EmitCallIndirect(std::vector<uint8_t> &out, const std::vector<CompiledFunctions> &functions, const Instruction &instr,
                             size_t &stack_depth) {
    if (instr.immediate < 0 || static_cast<uint64_t>(instr.immediate) >= functions.size()) {
        std::cout << "invalid call function index " << instr.immediate << '\n';
        return false;
    }

    const CompiledFunctions &callee = functions[instr.immediate];
    const size_t arg_count = callee.params.size();
    const size_t result_count = callee.results.size();

    AppendWord(out, 0xF94003E1U); // ldr x1, [sp] -> load table index from stack top into x1
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10 -> pop table index from stack
    AppendWord(out, 0x910003E2U); // mov x2, sp -> pass argument stack top pointer in x2

    // Save x0 (locals base pointer) across helper call.
    AppendWord(out, 0xD10043FFU); // sub sp, sp, #0x10
    AppendWord(out, 0xF90003E0U); // str x0, [sp]

    EmitMovXImm(out, 0U, arg_count);                                         // load argument count into x3
    CallHelperFun(out, reinterpret_cast<uint64_t>(&WasmCallIndirectHelper)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)

    AppendWord(out, 0xAA0003E3U); // mov x3, x0

    // Restore x0 (locals base pointer) after helper call.
    AppendWord(out, 0xF94003E0U); // ldr x0, [sp]
    AppendWord(out, 0x910043FFU); // add sp, sp, #0x10

    EmitStackCleanup(out, arg_count);
    stack_depth -= (arg_count + 1U);
    if (result_count != 0U) {
        AppendWord(out, 0xAA0303E1U); // mov x1, x3
        PushStack(out);
        ++stack_depth;
    }
    return true;
}

inline std::vector<uint8_t> CompileInstructions(size_t module_func_idx, const CompiledModule &module) {
    const CompiledFunctions &func = module.functions[module_func_idx];

    std::vector<uint8_t> out;
    std::vector<ControlContext> control_stack;
    size_t stack_depth = 0U;
    bool reached_function_end = false;
    for (const Instruction &instr : func.body) {
        switch (instr.opcode) {
        case vb::OPCode::LOCAL_GET:
            EmitLocalGet(out, instr.index);
            ++stack_depth;
            break;
        case vb::OPCode::GLOBAL_GET:
            EmitGlobalGet(out, instr.index);
            ++stack_depth;
            break;
        case vb::OPCode::LOCAL_SET:
            EmitLocalSet(out, instr.index);
            --stack_depth;
            break;
        case vb::OPCode::GLOBAL_SET:
            EmitGlobalSet(out, instr.index);
            --stack_depth;
            break;
        case vb::OPCode::LOCAL_TEE:
            EmitLocalTee(out, instr.index);
            break;
        case vb::OPCode::I32_CONST:
        case vb::OPCode::I64_CONST:
            EmitMovXImm(out, 1U, static_cast<uint64_t>(instr.immediate));
            PushStack(out);
            ++stack_depth;
            break;
        case vb::OPCode::CALL:
            if (!EmitCall(out, module.functions, instr, stack_depth)) {
                return {};
            }
            break;
        case vb::OPCode::CALL_INDIRECT:
            if (!EmitCallIndirect(out, module.functions, instr, stack_depth)) {
                return {};
            }
            break;
        case vb::OPCode::I32_ADD:
        case vb::OPCode::I64_ADD:
            EmitAdd(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::I32_SUB:
        case vb::OPCode::I64_SUB:
            EmitSub(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::I32_MUL:
        case vb::OPCode::I64_MUL:
            EmitMul(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::I32_DIV_S:
        case vb::OPCode::I32_DIV_U:
        case vb::OPCode::I64_DIV_S:
        case vb::OPCode::I64_DIV_U:
            EmitDiv(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::I32_LT_S:
        case vb::OPCode::I64_LT_S:
            EmitLtS(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::I32_GE_S:
        case vb::OPCode::I64_GE_S:
            EmitGeS(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::I32_LE_U:
        case vb::OPCode::I64_LE_U:
            EmitLeU(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::I32_CTZ:
        case vb::OPCode::I64_CTZ:
            EmitCtz(out, instr.opcode);
            break;
        case vb::OPCode::I32_EQZ:
        case vb::OPCode::I64_EQZ:
            EmitEqz(out, instr.opcode);
            break;
        case vb::OPCode::I32_EQ:
        case vb::OPCode::I64_EQ:
            EmitEq(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::I32_GT_U:
        case vb::OPCode::I64_GT_U:
            EmitGtU(out, instr.opcode);
            --stack_depth;
            break;
        case vb::OPCode::IF:
        case vb::OPCode::BLOCK:
        case vb::OPCode::LOOP: {
            size_t branch_pos = 0U;
            if (instr.opcode == vb::OPCode::IF) {
                branch_pos = EmitIF(out);
                --stack_depth;
            }
            size_t loop_head_pos = static_cast<size_t>(-1);
            if (instr.opcode == vb::OPCode::LOOP) {
                loop_head_pos = out.size();
            }
            size_t results = 0U;
            if (instr.immediate == 0x40) {
                results = 0U;
            } else if (instr.immediate == static_cast<int64_t>(WasmValueType::I32) || instr.immediate == static_cast<int64_t>(WasmValueType::I64)) {
                results = 1U;
            } else {
                std::cout << "unsupported control block type" << '\n';
                return {};
            }
            control_stack.push_back(ControlContext{instr.opcode, stack_depth, results, branch_pos, static_cast<size_t>(-1), loop_head_pos, {}});
            break;
        }
        case vb::OPCode::ELSE:
            if (control_stack.empty() || control_stack.back().opcode != vb::OPCode::IF) {
                std::cout << "cannot compile ELSE without matching IF" << '\n';
                return {};
            }
            control_stack.back().branch_to_end = EmitELSE(out, control_stack.back().branch_to_else_or_end);
            if (control_stack.back().branch_to_end == static_cast<size_t>(-1)) {
                return {};
            }
            stack_depth = control_stack.back().stack_depth;
            break;
        case vb::OPCode::DROP: {
            EmitStackCleanup(out, 1U);
            --stack_depth;
            break;
        }
        case vb::OPCode::END:
            if (!control_stack.empty()) {
                const ControlContext context = control_stack.back();
                control_stack.pop_back();
                if (context.opcode == vb::OPCode::IF) {
                    if (context.branch_to_end == static_cast<size_t>(-1)) {
                        if (!PatchCBZW1(out, context.branch_to_else_or_end, out.size())) {
                            return {};
                        }
                    } else if (!PatchB(out, context.branch_to_end, out.size())) {
                        return {};
                    }
                }
                for (const size_t branch_pos : context.branches) {
                    if (!PatchB(out, branch_pos, out.size())) {
                        return {};
                    }
                }
                stack_depth = context.stack_depth + context.result_count;
                break;
            }
            EmitReturn(out, func, stack_depth);
            reached_function_end = true;
            break;
        case vb::OPCode::BR:
        case vb::OPCode::BR_IF: {
            const bool conditional = (instr.opcode == vb::OPCode::BR_IF);
            size_t skip_pos = 0U;
            if (conditional) {
                skip_pos = EmitIF(out);
                --stack_depth;
            }
            if (instr.index > control_stack.size()) {
                std::cout << "invalid branch label depth" << '\n';
                return {};
            }
            if (instr.index == control_stack.size()) {
                EmitReturn(out, func, stack_depth);
            } else {
                ControlContext &target = control_stack[control_stack.size() - 1U - instr.index];
                if (stack_depth < target.stack_depth + target.result_count) {
                    std::cout << "insufficient branch operands" << '\n';
                    return {};
                }
                if (target.opcode == vb::OPCode::LOOP) {
                    const size_t branch_pos = out.size();
                    AppendWord(out, vb::BRANCH_OPCODE);
                    PatchB(out, branch_pos, target.loop_head_pos);
                } else {
                    const size_t discarded = stack_depth - target.stack_depth - target.result_count;
                    if (target.result_count != 0U && discarded != 0U) {
                        AppendWord(out, 0xF94003E1U);
                    }
                    EmitStackCleanup(out, discarded);
                    if (target.result_count != 0U && discarded != 0U) {
                        AppendWord(out, 0xF90003E1U);
                    }
                    target.branches.push_back(out.size());
                    AppendWord(out, vb::BRANCH_OPCODE);
                }
            }
            if (conditional && !PatchCBZW1(out, skip_pos, out.size())) {
                return {};
            }
            break;
        }
        case vb::OPCode::NOP:
            break;
        case vb::OPCode::RETURN:
            EmitReturn(out, func, stack_depth);
            break;
        default:
            std::cout << "cannot compile opcode " << static_cast<unsigned>(instr.opcode) << '\n';
            return {};
        }
    }

    if (!control_stack.empty() || !reached_function_end) {
        std::cout << "cannot compile control block or function without END" << '\n';
        return {};
    }
    return out;
}

inline void BindJITTable(const ByteReader &br, CompiledModule &module) {
    module.functions = br.GetCompiledFunctions();
    const std::vector<ExpFunc> &exp = br.GetExportedFunctions();
    for (const ExpFunc &item : exp) {
        if (item.kind == 0U && item.idx < module.functions.size()) {
            module.functions[item.idx].name = item.name;
        }
    }

    module.elements.clear();
    const std::vector<uint32_t> &element_functions = br.GetElementFunctions();
    for (const auto &fun_idx : element_functions) {
        if (fun_idx >= module.functions.size()) {
            std::cout << "invalid element function index " << fun_idx << '\n';
        } else {
            module.elements.push_back(fun_idx);
        }
    }

    // Compile each Code-section body, then place that machine code at the JIT
    // entry selected by the same func_index the Export section stored.
    std::vector<std::vector<uint8_t>> machine(module.functions.size());
    size_t bytes = Slot_Size;
    for (size_t i = 0; i < module.functions.size(); ++i) {
        machine[i] = CompileInstructions(i, module);
        // 16 Bits alignment
        bytes += (machine[i].size() + 15U) & ~15U;
    }
    if (!module.code.Allocate(bytes)) {
        std::cout << "failed to allocate JIT memory for " << module.file_name << '\n';
        return;
    }

    module.entries.resize(machine.size());
    for (size_t i = 0; i < machine.size(); ++i) {
        if (machine[i].empty()) {
            std::cout << "failed to compile function " << i << '\n';
            continue;
        }
        uint8_t *const entry = module.code.Emit(machine[i]);
        if (entry == nullptr) {
            std::cout << "failed to emit JIT entry for function " << i << '\n';
            continue;
        }
        module.entries[i].params = module.functions[i].params;
        module.entries[i].results = module.functions[i].results;
        module.entries[i].slot_count = static_cast<uint32_t>(module.functions[i].params.size()) + module.functions[i].decl_cnt;
        module.entries[i].entry = reinterpret_cast<JitEntry>(entry); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    }
    for (const ExpFunc &item : exp) {
        if (item.kind == 0U && item.idx < module.entries.size()) {
            module.exports[item.name] = item.idx;
        }
    }

    module.globals.clear();
    for (const GlobalType &global : br.GetGlobals()) {
        uint64_t value = 0U;
        if (global.initial.opcode == vb::OPCode::I32_CONST) {
            value = static_cast<uint32_t>(global.initial.immediate);
        } else if (global.initial.opcode == vb::OPCode::I64_CONST) {
            value = static_cast<uint64_t>(global.initial.immediate);
        } else if (global.initial.opcode == vb::OPCode::GLOBAL_GET || global.initial.opcode == vb::OPCode::GLOBAL_SET) {
            if (global.initial.index >= module.globals.size()) {
                std::cout << "invalid global initializer index " << global.initial.index << '\n';
                return;
            }
            value = module.globals[global.initial.index];
        } else {
            std::cout << "unsupported global initializer opcode " << static_cast<unsigned>(global.initial.opcode) << '\n';
            return;
        }
        module.globals.push_back(value);
    }

    if (!module.code.ProtectExecutable()) {
        std::cout << "failed to mark JIT memory executable for " << module.file_name << '\n';
    }
}

inline CompiledModule ParseWasm(const std::string &file_path) {
    CompiledModule module;
    module.file_name = file_path;
    if (file_path.empty()) {
        return module;
    }

    std::ifstream file(file_path, std::ios::binary);
    if (!file.is_open()) {
        std::cout << "failed to open " << file_path << '\n';
        return module;
    }

    // Parse wasm file
    std::cout << "=========================== Parsing WASM ===========================" << '\n';
    std::cout << "Open " << file_path << "..." << '\n';
    const std::vector<uint8_t> stream{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    ByteReader br(stream);
    br.ParseHeader();
    br.ParseSections();

    // Bind to machine code
    BindJITTable(br, module);

    return module;
}

inline bool RunAssert(const Module &module, CompiledModule &compiled) {
    bool res = true;
    struct sigaction previous_action {};
    if (!InstallWasmTrapSignalHandler(previous_action)) {
        return false;
    }

    for (const Function &test : module.fun) {
        // map<function_name, index>
        const std::unordered_map<std::string, uint32_t>::const_iterator found = compiled.exports.find(test.act.field);
        if (found == compiled.exports.end() || found->second >= compiled.entries.size()) {
            std::cout << "FAIL missing " << test.act.field << '\n';
            res = false;
            continue;
        }
        const JitFunc &jit = compiled.entries[found->second];
        if (jit.entry == nullptr || test.act.args.size() != jit.params.size()) {
            std::cout << "FAIL invalid invocation " << test.act.field << '\n';
            res = false;
            continue;
        }
        const uint32_t slot_count = (jit.slot_count == 0U) ? 1U : jit.slot_count;
        std::vector<uint64_t> slots(slot_count, 0U);
        for (size_t i = 0; i < test.act.args.size() && i < slots.size(); ++i) {
            slots[i] = test.act.args[i].value;
        }

        sigjmp_buf env;
        g_wasm_trap_env = &env;
        g_active_module = &compiled;
        const int trap_code = sigsetjmp(env, 1); // NOLINT(cert-err52-cpp)
        if (trap_code == 0) {
            const uint64_t result = jit.entry(slots.data());
            if (test.exp.args.size() == 0) {
                std::cout << "PASS: " << test.act.field << '\n';
                g_wasm_trap_env = nullptr;
                g_active_module = nullptr;
                continue;
            } else {
                const uint64_t expected = test.exp.args[0].value;
                if (result == expected) {
                    std::cout << "PASS: " << test.act.field << " => " << result << '\n';
                } else {
                    std::cout << "FAIL: " << test.act.field << " got " << result << " expected " << expected << '\n';
                    res = false;
                }
            }
        } else {
            const int expected_code = ExpectedTrapCode(test);
            if (expected_code != static_cast<int>(TrapCode::None) && trap_code != expected_code) {
                std::cout << "FAIL: " << test.act.field << " trap code " << trap_code << " expected " << expected_code << " (" << test.text << ")\n";
                res = false;
            } else {
                std::cout << "PASS: " << test.act.field << " trapped " << test.text << '\n';
            }
        }
        g_wasm_trap_env = nullptr;
        g_active_module = nullptr;
    }

    if (sigaction(SIGTRAP, &previous_action, nullptr) != 0) {
        std::cerr << "failed to restore SIGTRAP handler" << '\n';
        res = false;
    }
    return res;
}

inline bool RunWasmCommands(const Commands &cmd) {
    if (cmd.ls.empty()) {
        std::cout << "No Wasm modules were loaded" << '\n';
        return false;
    }

    PrintCommands(cmd);

    std::vector<CompiledModule> compiled;
    for (const Module &module : cmd.ls) {
        compiled.push_back(ParseWasm(module.file_name));
    }

    bool res = true;
    for (size_t i = 0; i < cmd.ls.size(); ++i) {
        std::cout << "JIT map " << compiled[i].file_name << " functions " << compiled[i].functions.size() << '\n';
        res &= RunAssert(cmd.ls[i], compiled[i]);
    }

    return res;
}

inline int RunWasmJson(const std::string &json_path) {
    if (json_path.empty()) {
        std::cout << "json path is empty" << '\n';
        return 1;
    }
    const Commands cmd = ReadJson(json_path);
    return RunWasmCommands(cmd) ? 0 : 1;
}
