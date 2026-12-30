#include <algorithm>
#include <csetjmp>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <ucontext.h>
#include <unordered_map>
#include <vector>

#include "byte_reader.hpp"
#include "data_types.hpp"
#include "json_helper.hpp"

inline sigjmp_buf *g_wasm_trap_env = nullptr;

inline void WasmTrapSignalHandler(int signal, siginfo_t *info, void *context) {
    if (signal != SIGTRAP || info == nullptr || info->si_code != TRAP_BRKPT || g_wasm_trap_env == nullptr) {
        std::abort();
    }
    const auto *const machine_context = static_cast<const ucontext_t *>(context);
    siglongjmp(*g_wasm_trap_env, static_cast<int>(machine_context->uc_mcontext.regs[0]));
}

inline bool InstallWasmTrapSignalHandler(struct sigaction &previous_action) {
    struct sigaction action = {};
    action.sa_sigaction = WasmTrapSignalHandler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTRAP, &action, &previous_action) != 0) {
        std::cerr << "failed to install SIGTRAP handler" << '\n';
        return false;
    }
    return true;
}

inline TrapCode ExpectedTrapCode(const Function &test) {
    if (test.text == "integer divide by zero") {
        return TrapCode::IntegerDivideByZero;
    }
    if (test.text == "integer overflow") {
        return TrapCode::IntegerOverflow;
    }
    if (test.text == "undefined element" || test.text == "uninitialized element") {
        return TrapCode::TableOutOfBounds;
    }
    if (test.text == "indirect call type mismatch") {
        return TrapCode::TypeMismatch;
    }
    if (test.text == "unreachable") {
        return TrapCode::Unreachable;
    }
    if (test.text == "out of bounds memory access") {
        return TrapCode::MemoryOutOfBounds;
    }
    if (test.text == "call stack exhausted") {
        return TrapCode::StackOverflow;
    }
    return TrapCode::None;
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

inline bool PatchInstruction(std::vector<uint8_t> &out, size_t branch_pos, size_t target_pos, uint32_t opcode, uint32_t immediate_mask,
                             uint32_t immediate_shift) {
    const uint32_t imm = static_cast<uint32_t>(GetImmediate(branch_pos, target_pos)) & immediate_mask;
    const uint32_t word = opcode | (imm << immediate_shift);
    PatchPlaceHolder(out, branch_pos, word);
    return true;
}

inline bool PatchCBZW1(std::vector<uint8_t> &out, size_t branch_pos, size_t target_pos) {
    return PatchInstruction(out, branch_pos, target_pos, vb::GetCBZInstruction(1U, false), vb::BRANCH_IMM19_MASK, 5U);
}

inline bool PatchB(std::vector<uint8_t> &out, size_t branch_pos, size_t target_pos) {
    return PatchInstruction(out, branch_pos, target_pos, vb::BRANCH_OPCODE, vb::BRANCH_IMM26_MASK, 0U);
}

inline size_t EmitBranchNotEqual(std::vector<uint8_t> &out) {
    const size_t branch_pos = out.size();
    vb::BranchNotEqual(out);
    return branch_pos;
}

inline void PatchBranchNotEqual(std::vector<uint8_t> &out, size_t branch_pos, size_t target_pos) {
    PatchInstruction(out, branch_pos, target_pos, vb::BNE_OPCODE, vb::BRANCH_IMM19_MASK, 5U);
}

inline void EmitTrapInstruction(std::vector<uint8_t> &out, TrapCode code) {
    vb::MovRegisterImm(out, 0U, static_cast<uint64_t>(code));
    vb::Trap(out);
}

inline void EmitLocalGet(std::vector<uint8_t> &out, uint32_t index) {
    vb::LdrRegisterFromRegister(out, 1U, index);
    vb::PushStack(out);
}

inline bool ValidateGlobalIndex(const CompiledModule &module, uint32_t index) {
    if (index >= module.globals.size()) {
        std::cout << "invalid global index " << index << '\n';
        return false;
    }
    const GlobalType &global = module.globals[index];
    if ((global.val_type != WasmValueType::I32 && global.val_type != WasmValueType::I64) || global.mut > 1U) {
        std::cout << "unsupported global type or mutability at index " << index << '\n';
        return false;
    }
    return true;
}

inline bool EmitGlobalGet(std::vector<uint8_t> &out, const CompiledModule &module, uint32_t index, size_t &stack_depth) {
    if (!ValidateGlobalIndex(module, index)) {
        return false;
    }
    const GlobalType &global = module.globals[index];
    const bool is64bit = global.val_type == WasmValueType::I64;
    // If the global is immutable, load its value directly. Otherwise, load it from memory.
    if (global.mut == 0U) {
        const uint64_t value = (is64bit ? global.value : static_cast<uint32_t>(global.value));
        vb::MovRegisterImm(out, 1U, value);
    } else {
        vb::MovRegisterImm(out, 16U,
                           reinterpret_cast<uint64_t>(&global.value)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        vb::LdrRegisterFromBase(out, 1U, 16U, 0U, is64bit);
    }
    vb::PushStack(out);
    ++stack_depth;
    return true;
}

inline void EmitLocalTee(std::vector<uint8_t> &out, uint32_t index) {
    vb::LdrRegisterFromStack(out, 1U, 0U);
    vb::StrRegisterToRegister(out, 1U, index); // store x1 into the local variable at the given index
}

inline void EmitLocalSet(std::vector<uint8_t> &out, uint32_t index) {
    EmitLocalTee(out, index);
    vb::IncreaseStack(out); // pop stack after setting local
}

inline bool EmitGlobalSet(std::vector<uint8_t> &out, const CompiledModule &module, uint32_t index, size_t &stack_depth) {
    if (!ValidateGlobalIndex(module, index)) {
        return false;
    }
    const GlobalType &global = module.globals[index];
    if (global.mut == 0U || stack_depth == 0U) {
        std::cout << "immutable global or missing global.set operand at index " << index << '\n';
        return false;
    }
    vb::LdrRegisterFromStack(out, 1U, 0U, global.val_type == WasmValueType::I64);
    vb::MovRegisterImm(out, 16U,
                       reinterpret_cast<uint64_t>(&global.value)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    // Store a normalized 64-bit slot; loading w1 above clears the high i32 bits.
    vb::StrRegisterToBase(out, 1U, 16U, 0U);
    vb::IncreaseStack(out);
    --stack_depth;
    return true;
}

inline void LoadStack(std::vector<uint8_t> &out) {
    vb::LdrRegisterFromStack(out, 2U, 0U);
    vb::IncreaseStack(out); // pop stack after loading x2
    vb::LdrRegisterFromStack(out, 1U, 0U);
}

inline void EmitMemoryAddress(std::vector<uint8_t> &out, const LinearMemory &memory, const Instruction &instr, uint32_t address_slot,
                              uint32_t access_width) {
    vb::LdrRegisterFromStack(out, 1U, address_slot * (Slot_Size / sizeof(uint32_t)), false);
    vb::MovRegisterImm(out, 2U, instr.immediate);
    vb::AddRegister(out, 1U, 1U, 2U);
    vb::MovRegisterImm(out, 2U, access_width);
    vb::AddRegister(out, 4U, 1U, 2U);
    vb::MovRegisterImm(out, 16U,
                       reinterpret_cast<uint64_t>(&memory.byte_size)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    vb::LdrRegisterFromBase(out, 2U, 16U, 0U);
    vb::CompareRegisters(out, 4U, 2U);
    vb::CsetRegister(out, 3U, vb::Arm64Condition::LS, false);
    vb::CompareZero(out, 3U, false);
    const size_t in_bounds = EmitBranchNotEqual(out);
    EmitTrapInstruction(out, TrapCode::MemoryOutOfBounds);
    PatchBranchNotEqual(out, in_bounds, out.size());

    vb::MovRegisterImm(out, 16U,
                       reinterpret_cast<uint64_t>(&memory.base)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    vb::LdrRegisterFromBase(out, 16U, 16U, 0U);
    vb::AddRegister(out, 1U, 1U, 16U);
}

inline bool EmitLoad(std::vector<uint8_t> &out, const CompiledModule &module, const Instruction &instr) {
    if (module.memory == nullptr) {
        std::cout << "linear memory not initialized\n";
        return false;
    }

    const uint32_t access_width = instr.opcode == vb::OPCode::I32_LOAD ? 4U : 1U;
    EmitMemoryAddress(out, *module.memory, instr, 0U, access_width);
    if (instr.opcode == vb::OPCode::I32_LOAD) {
        vb::LdrRegisterFromBase(out, 1U, 1U, 0U, false);
    } else if (instr.opcode == vb::OPCode::I32_LOAD8_S) {
        vb::LdrByteSignedFromBase(out, 1U, 1U);
    } else {
        vb::LdrByteUnsignedFromBase(out, 1U, 1U);
    }
    vb::StrRegisterToStack(out, 1U);
    return true;
}

inline bool EmitStore(std::vector<uint8_t> &out, const std::unique_ptr<LinearMemory> &memory, const Instruction &instr) {
    if (memory == nullptr) {
        std::cout << "linear memory not initialized\n";
        return false;
    }

    uint32_t access_width = 0U;
    switch (instr.opcode) {
    case vb::OPCode::I32_STORE:
        access_width = 4U;
        break;
    case vb::OPCode::I32_STORE8:
        access_width = 1U;
        break;
    case vb::OPCode::I32_STORE16:
        access_width = 2U;
        break;
    default:
        std::cout << "unsupported store opcode " << static_cast<unsigned>(instr.opcode) << '\n';
        return false;
    }

    EmitMemoryAddress(out, *memory, instr, 1U, access_width);
    vb::LdrRegisterFromStack(out, 2U, 0U, false);
    if (instr.opcode == vb::OPCode::I32_STORE) {
        vb::StrRegisterToBase(out, 2U, 1U, 0U, false);
    } else if (instr.opcode == vb::OPCode::I32_STORE16) {
        vb::StrHalfwordToBase(out, 2U, 1U);
    } else {
        vb::StrByteToBase(out, 2U, 1U);
    }
    vb::IncreaseStack(out);
    vb::IncreaseStack(out);
    return true;
}

inline uint32_t GrowLinearMemory(LinearMemory *memory, uint32_t grow_pages) {
    const uint32_t old_pages = static_cast<uint32_t>(memory->byte_size / Wasm_Page_Size);
    const uint32_t max_pages = memory->max_pages.value_or(Wasm_Page_Size);
    if (grow_pages > (max_pages - old_pages)) {
        return UINT32_MAX;
    }
    if (grow_pages == 0U) {
        return old_pages;
    }
    const uint64_t new_size = (static_cast<uint64_t>(old_pages) + grow_pages) * Wasm_Page_Size;
    if (new_size > std::numeric_limits<size_t>::max() || new_size > memory->bytes.max_size()) {
        return UINT32_MAX;
    }
    try {
        memory->bytes.resize(static_cast<size_t>(new_size), 0U);
    } catch (const std::bad_alloc &) {
        return UINT32_MAX;
    } catch (const std::length_error &) {
        return UINT32_MAX;
    }
    memory->RefreshBounds();
    return old_pages;
}

inline bool EmitMemory(std::vector<uint8_t> &out, const std::unique_ptr<LinearMemory> &memory, const Instruction &instr) {
    if (memory == nullptr || instr.index != 0U) {
        std::cout << "invalid memory index or missing memory\n";
        return false;
    }

    // Handle memory-related MEMORY_SIZE instructions
    if (instr.opcode == vb::OPCode::MEMORY_SIZE) {
        vb::MovRegisterImm(out, 16U,
                           reinterpret_cast<uint64_t>(&memory->byte_size)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        vb::LdrRegisterFromBase(out, 1U, 16U, 0U);
        vb::MovRegisterImm(out, 2U, Wasm_Page_Size);
        vb::DivRegister(out, 1U, 1U, 2U, true, false);
        vb::PushStack(out);
    } else {
        // Handle memory-related MEMORY_GROW instructions
        vb::LdrRegisterFromStack(out, 1U, 0U, false);

        // save registers before calling GrowLinearMemory
        vb::SaveRegister(out, 0U);
        vb::SaveRegister(out, 30U);

        vb::MovRegisterImm(out, 0U,
                           reinterpret_cast<uint64_t>(memory.get())); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        vb::MovRegisterImm(out, 16U,
                           reinterpret_cast<uint64_t>(&GrowLinearMemory)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        vb::BlrRegister(out, 16U);           // call helper function GrowLinearMemory with arguments in x0 and x1, return value in x0
        vb::MovRegister(out, 1U, 0U, false); // copy return value from x0 to x1

        // restore registers after calling GrowLinearMemory
        vb::RestoreRegister(out, 30U);
        vb::RestoreRegister(out, 0U);

        vb::StrRegisterToStack(out, 1U); // store the result of GrowLinearMemory from register x1 to stack
    }
    return true;
}

inline void EmitAdd(std::vector<uint8_t> &out, vb::OPCode op) {
    LoadStack(out);

    if (op == vb::OPCode::I32_ADD) {
        // add w1, w1, w2
        vb::AddRegister(out, 1U, 1U, 2U, false);
    } else if (op == vb::OPCode::I64_ADD) {
        // add x1, x1, x2
        vb::AddRegister(out, 1U, 1U, 2U);
    }

    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]）
    vb::StrRegisterToStack(out, 1U);
}

inline void EmitSub(std::vector<uint8_t> &out, vb::OPCode op) {
    LoadStack(out);

    if (op == vb::OPCode::I32_SUB) {
        // sub w1, w1, w2
        vb::SubRegister(out, 1U, 1U, 2U, false);
    } else if (op == vb::OPCode::I64_SUB) {
        // sub x1, x1, x2
        vb::SubRegister(out, 1U, 1U, 2U);
    }

    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]）
    vb::StrRegisterToStack(out, 1U);
}

inline void EmitMul(std::vector<uint8_t> &out, vb::OPCode op) {
    LoadStack(out);

    // mul w1, w1, w2
    if (op == vb::OPCode::I32_MUL) {
        // mul w1, w1, w2
        vb::MulRegister(out, 1U, 1U, 2U, false);
    } else if (op == vb::OPCode::I64_MUL) {
        // mul x1, x1, x2
        vb::MulRegister(out, 1U, 1U, 2U);
    }

    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]）
    // 写入 w1 同时将 x1 高 32 位清零
    vb::StrRegisterToStack(out, 1U);
}

inline void EmitDiv(std::vector<uint8_t> &out, vb::OPCode op) {
    LoadStack(out); // Load the top two values from the stack into registers x1 and x2.

    const bool is64bit = (op == vb::OPCode::I64_DIV_S || op == vb::OPCode::I64_DIV_U);
    vb::CompareZero(out, 2U, is64bit);
    const size_t nonzero_divisor = EmitBranchNotEqual(out);
    EmitTrapInstruction(out, TrapCode::IntegerDivideByZero);
    PatchBranchNotEqual(out, nonzero_divisor, out.size());

    const bool is_signed = (op == vb::OPCode::I32_DIV_S || op == vb::OPCode::I64_DIV_S);
    if (is_signed) {
        constexpr uint64_t i32_min_signed_bits = uint64_t{1} << 31U;
        constexpr uint64_t i64_min_signed_bits = uint64_t{1} << 63U;
        vb::MovRegisterImm(out, 3U, is64bit ? i64_min_signed_bits : i32_min_signed_bits);
        vb::CompareRegisters(out, 1U, 3U, is64bit);
        const size_t non_minimum = EmitBranchNotEqual(out);

        vb::MovRegisterImm(out, 3U, is64bit ? UINT64_MAX : UINT32_MAX);
        vb::CompareRegisters(out, 2U, 3U, is64bit);
        const size_t non_minus_one = EmitBranchNotEqual(out);

        EmitTrapInstruction(out, TrapCode::IntegerOverflow);
        PatchBranchNotEqual(out, non_minimum, out.size());
        PatchBranchNotEqual(out, non_minus_one, out.size());
    }

    vb::DivRegister(out, 1U, 1U, 2U, is64bit, is_signed);
    vb::StrRegisterToStack(out, 1U);
}

inline vb::Arm64Condition GetArm64Condition(const CondCode cc) {
    switch (cc) {
    case CondCode::NE:
        return vb::Arm64Condition::NE;
    case CondCode::EQ:
        return vb::Arm64Condition::EQ;
    case CondCode::CC:
        return vb::Arm64Condition::CC;
    case CondCode::CS:
        return vb::Arm64Condition::CS;
    case CondCode::PL:
        return vb::Arm64Condition::PL;
    case CondCode::MI:
        return vb::Arm64Condition::MI;
    case CondCode::VC:
        return vb::Arm64Condition::VC;
    case CondCode::VS:
        return vb::Arm64Condition::VS;
    case CondCode::LS:
        return vb::Arm64Condition::LS;
    case CondCode::HI:
        return vb::Arm64Condition::HI;
    case CondCode::LT:
        return vb::Arm64Condition::LT;
    case CondCode::GE:
        return vb::Arm64Condition::GE;
    case CondCode::LE:
        return vb::Arm64Condition::LE;
    case CondCode::GT:
        return vb::Arm64Condition::GT;
    default:
        throw std::invalid_argument("Unsupported Cond Code: " + std::to_string(static_cast<uint16_t>(cc)));
    }
}

inline void EmitCondCompareSet(std::vector<uint8_t> &out, vb::OPCode op, const CondCode cc) {
    LoadStack(out);
    if (op == vb::OPCode::I32_LT_S || op == vb::OPCode::I32_GE_S || op == vb::OPCode::I32_LE_U || op == vb::OPCode::I32_EQ ||
        op == vb::OPCode::I32_GT_U || op == vb::OPCode::I32_NE || op == vb::OPCode::I32_GE_U || op == vb::OPCode::I32_LE_S) {
        // cmp w1, w2
        vb::CompareRegisters(out, 1U, 2U, false);
        // cset w1, <cc>
        vb::CsetRegister(out, 1U, GetArm64Condition(cc), false);
    } else if (op == vb::OPCode::I64_LE_U || op == vb::OPCode::I64_EQ || op == vb::OPCode::I64_GT_U) {
        // cmp x1, x2
        vb::CompareRegisters(out, 1U, 2U);
        // cset x1, <cc>
        vb::CsetRegister(out, 1U, GetArm64Condition(cc));
    } else {
        UNREACHABLE(, "Unsupported opcode for cond compare: " << static_cast<unsigned>(op));
    }

    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]） (写回 Wasm 操作数栈)
    vb::StrRegisterToStack(out, 1U);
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
    vb::LdrRegisterFromStack(out, 1U, 0U, true); // ldr x1, [sp]
    if (op == vb::OPCode::I32_CTZ) {
        // rbit w1, w1
        vb::RbitRegister(out, 1U, 1U, false);
        // clz w1, w1
        vb::ClzRegister(out, 1U, 1U, false);
    } else if (op == vb::OPCode::I64_CTZ) {
        // rbit x1, x1
        vb::RbitRegister(out, 1U, 1U);
        // clz x1, x1
        vb::ClzRegister(out, 1U, 1U);
    }
    // str x1, [sp]  把当前 x1 的值写回栈顶槽位（[sp]）
    vb::StrRegisterToStack(out, 1U);
}

inline void EmitEqz(std::vector<uint8_t> &out, vb::OPCode op) {
    const bool is64bit = op == vb::OPCode::I64_EQZ;
    vb::LdrRegisterFromStack(out, 1U, 0U, is64bit);
    vb::CompareZero(out, 1U, is64bit);
    vb::CsetRegister(out, 1U, vb::Arm64Condition::EQ, false);
    vb::StrRegisterToStack(out, 1U); // str x1, [sp]
}

inline size_t EmitIF(std::vector<uint8_t> &out) {
    vb::LdrRegisterFromStack(out, 1U, 0U, false);
    vb::IncreaseStack(out);
    const size_t branch_pos = out.size();
    // cbz w1, <else_or_end_if>; imm19 is patched after the else/end target is known.
    vb::CbzRegister(out, 1U, false);
    return branch_pos;
}

inline size_t EmitELSE(std::vector<uint8_t> &out, size_t branch_pos) {
    const size_t jump_to_end_pos = out.size();
    // b <end_if>; imm26 is patched at END when the end_if address is known.
    vb::Branch(out);
    if (!PatchCBZW1(out, branch_pos, out.size())) {
        return static_cast<size_t>(-1);
    }
    return jump_to_end_pos;
}

inline void EmitStackCleanup(std::vector<uint8_t> &out, size_t slots) {
    while (slots != 0U) {
        const size_t chunk = slots > Max_Chunk_Size ? Max_Chunk_Size : slots;
        // add sp, sp, #(chunk * Slot_Size) -> MaxSize = Max_Chunk_Size(255) × Slot_Size(16) = 4080
        vb::AddStackImmediate(out, static_cast<uint32_t>(chunk * Slot_Size));
        slots -= chunk;
    }
}

inline void EmitStackAllocation(std::vector<uint8_t> &out, size_t slots) {
    while (slots != 0U) {
        const size_t chunk = slots > Max_Chunk_Size ? Max_Chunk_Size : slots;
        vb::SubStackImmediate(out, static_cast<uint32_t>(chunk * Slot_Size));
        slots -= chunk;
    }
}

inline void EmitReturn(std::vector<uint8_t> &out, const CompiledFunctions &func, size_t stack_depth) {
    // Empty -> no results
    // Non empty -> load result into x0 before ret(ldr x0, [sp])
    if (!func.results.empty()) {
        vb::LdrRegisterFromStack(out, 0U, 0U);
    }
    EmitStackCleanup(out, stack_depth);
    vb::Return(out); // ret
}

inline void EmitJITCall(std::vector<uint8_t> &out, const CompiledModule &module, size_t function_index) {
    const CompiledFunctions &callee = module.functions[function_index];
    const size_t arg_count = callee.params.size();
    const size_t slot_count = arg_count + callee.decl_cnt;
    const size_t initialized_slots = slot_count == 0U ? 1U : slot_count;
    const size_t frame_slots = (initialized_slots + 1U) / 2U;

    vb::MovRegisterImm(out, 16U,
                       reinterpret_cast<uint64_t>(&module.entries[function_index].entry)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    vb::LdrRegisterFromBase(out, 16U, 16U, 0U);
    vb::CompareZero(out, 16U);
    const size_t valid_entry = EmitBranchNotEqual(out);
    EmitTrapInstruction(out, TrapCode::Unreachable);
    PatchBranchNotEqual(out, valid_entry, out.size());

    vb::MovStackToRegister(out, 2U);
    vb::SaveRegister(out, 0U);
    vb::SaveRegister(out, 30U);
    EmitStackAllocation(out, frame_slots);
    vb::MovStackToRegister(out, 0U);

    // Callee locals use contiguous 8-byte slots, unlike the 16-byte operand stack.
    vb::MovRegister(out, 5U, 0U);
    vb::MovRegisterImm(out, 4U, initialized_slots);
    vb::MovRegisterImm(out, 3U, sizeof(uint64_t));
    vb::MovRegisterImm(out, 7U, 1U);
    const size_t zero_loop = out.size();
    vb::StrRegisterToBase(out, 31U, 5U, 0U);
    vb::AddRegister(out, 5U, 5U, 3U);
    vb::SubRegister(out, 4U, 4U, 7U);
    vb::CompareZero(out, 4U);
    const size_t more_locals = EmitBranchNotEqual(out);
    PatchBranchNotEqual(out, more_locals, zero_loop);

    if (arg_count != 0U) {
        vb::MovRegisterImm(out, 6U, (arg_count - 1U) * Slot_Size);
        vb::AddRegister(out, 2U, 2U, 6U);
        vb::MovRegister(out, 5U, 0U);
        vb::MovRegisterImm(out, 4U, arg_count);
        vb::MovRegisterImm(out, 6U, Slot_Size);
        const size_t copy_loop = out.size();
        vb::LdrRegisterFromBase(out, 1U, 2U, 0U);
        vb::StrRegisterToBase(out, 1U, 5U, 0U);
        vb::SubRegister(out, 2U, 2U, 6U);
        vb::AddRegister(out, 5U, 5U, 3U);
        vb::SubRegister(out, 4U, 4U, 7U);
        vb::CompareZero(out, 4U);
        const size_t more_args = EmitBranchNotEqual(out);
        PatchBranchNotEqual(out, more_args, copy_loop);
    }

    vb::BlrRegister(out, 16U);
    vb::MovRegister(out, 3U, 0U);
    EmitStackCleanup(out, frame_slots);
    vb::RestoreRegister(out, 30U);
    vb::RestoreRegister(out, 0U);
    EmitStackCleanup(out, arg_count);
    if (!callee.results.empty()) {
        vb::MovRegister(out, 1U, 3U);
        vb::PushStack(out);
    }
}

inline bool EmitCall(std::vector<uint8_t> &out, const CompiledModule &module, const Instruction &instr, size_t &stack_depth) {
    if (instr.index >= module.functions.size() || instr.index >= module.entries.size()) {
        std::cout << "invalid call function index " << instr.index << '\n';
        return false;
    }

    const CompiledFunctions &callee = module.functions[instr.index];
    if (stack_depth < callee.params.size() || callee.results.size() > 1U) {
        std::cout << "invalid call operands or unsupported result count" << '\n';
        return false;
    }

    EmitJITCall(out, module, instr.index);
    stack_depth = stack_depth - callee.params.size() + callee.results.size();
    return true;
}

inline bool EmitCallIndirect(std::vector<uint8_t> &out, const CompiledModule &module, const Instruction &instr, size_t &stack_depth) {
    if (instr.immediate != 0 || instr.index >= module.types.size()) {
        std::cout << "unsupported call_indirect table or invalid type index " << instr.immediate << ", " << instr.index << '\n';
        return false;
    }

    const FuncType &signature = module.types[instr.index];
    if (stack_depth < signature.params.size() + 1U || signature.results.size() > 1U) {
        std::cout << "invalid call_indirect operands or unsupported result count" << '\n';
        return false;
    }

    vb::LdrRegisterFromStack(out, 1U, 0U, false);
    vb::IncreaseStack(out);
    std::vector<size_t> completed_calls;
    for (size_t table_index = 0U; table_index < module.elements.size(); ++table_index) {
        vb::MovRegisterImm(out, 3U, table_index);
        vb::CompareRegisters(out, 1U, 3U);
        const size_t next_element = EmitBranchNotEqual(out);
        const uint32_t function_index = module.elements[table_index];
        if (function_index >= module.functions.size() || function_index >= module.entries.size()) {
            EmitTrapInstruction(out, TrapCode::TableOutOfBounds);
        } else {
            const CompiledFunctions &callee = module.functions[function_index];
            if (callee.params != signature.params || callee.results != signature.results) {
                EmitTrapInstruction(out, TrapCode::TypeMismatch);
            } else {
                EmitJITCall(out, module, function_index);
                completed_calls.push_back(out.size());
                vb::Branch(out);
            }
        }
        PatchBranchNotEqual(out, next_element, out.size());
    }
    EmitTrapInstruction(out, TrapCode::TableOutOfBounds);
    for (const size_t branch_pos : completed_calls) {
        PatchB(out, branch_pos, out.size());
    }
    stack_depth = stack_depth - signature.params.size() - 1U + signature.results.size();
    return true;
}

inline std::vector<uint8_t> CompileFunctionBody(size_t module_func_idx, const CompiledModule &module) {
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
            if (!EmitGlobalGet(out, module, instr.index, stack_depth)) {
                return {};
            }
            break;
        case vb::OPCode::LOCAL_SET:
            EmitLocalSet(out, instr.index);
            --stack_depth;
            break;
        case vb::OPCode::GLOBAL_SET:
            if (!EmitGlobalSet(out, module, instr.index, stack_depth)) {
                return {};
            }
            break;
        case vb::OPCode::LOCAL_TEE:
            EmitLocalTee(out, instr.index);
            break;
        case vb::OPCode::I32_LOAD:
        case vb::OPCode::I32_LOAD8_S:
        case vb::OPCode::I32_LOAD8_U:
            // stack_depth must be at least 1 for a valid load instruction
            if (stack_depth == 0U || !EmitLoad(out, module, instr)) {
                std::cout << "invalid load operand or memory\n";
                return {};
            }
            break;
        case vb::OPCode::I32_STORE:
        case vb::OPCode::I32_STORE8:
        case vb::OPCode::I32_STORE16:
            // stack_depth must be at least 2 for a valid store instruction
            if (stack_depth < 2U || !EmitStore(out, module.memory, instr)) {
                std::cout << "invalid i32.store operand or memory\n";
                return {};
            }
            stack_depth -= 2U;
            break;
        case vb::OPCode::MEMORY_SIZE:
        case vb::OPCode::MEMORY_GROW:
            if ((instr.opcode == vb::OPCode::MEMORY_GROW && stack_depth == 0U) || !EmitMemory(out, module.memory, instr)) {
                std::cout << "invalid memory size/grow operands\n";
                return {};
            }
            if (instr.opcode == vb::OPCode::MEMORY_SIZE) {
                ++stack_depth;
            }
            break;
        case vb::OPCode::I32_CONST:
        case vb::OPCode::I64_CONST:
            vb::MovRegisterImm(
                out, 1U, instr.opcode == vb::OPCode::I32_CONST ? static_cast<uint32_t>(instr.immediate) : static_cast<uint64_t>(instr.immediate));
            vb::PushStack(out);
            ++stack_depth;
            break;
        case vb::OPCode::CALL:
            if (!EmitCall(out, module, instr, stack_depth)) {
                return {};
            }
            break;
        case vb::OPCode::CALL_INDIRECT:
            if (!EmitCallIndirect(out, module, instr, stack_depth)) {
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
        case vb::OPCode::I32_GE_U:
        case vb::OPCode::I32_LE_S:
        case vb::OPCode::I32_NE:
            if (stack_depth < 2U) {
                std::cout << "insufficient comparison operands\n";
                return {};
            }
            EmitCondCompareSet(out, instr.opcode,
                               instr.opcode == vb::OPCode::I32_GE_U   ? CondCode::CS
                               : instr.opcode == vb::OPCode::I32_LE_S ? CondCode::LE
                                                                      : CondCode::NE);
            --stack_depth;
            break;
        case vb::OPCode::I32_CLZ:
            if (stack_depth == 0U) {
                std::cout << "insufficient clz operands\n";
                return {};
            }
            vb::LdrRegisterFromStack(out, 1U, 0U, false);
            vb::ClzRegister(out, 1U, 1U, false);
            vb::StrRegisterToStack(out, 1U);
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
                    vb::Branch(out);
                    PatchB(out, branch_pos, target.loop_head_pos);
                } else {
                    const size_t discarded = stack_depth - target.stack_depth - target.result_count;
                    if (target.result_count != 0U && discarded != 0U) {
                        vb::LdrRegisterFromStack(out, 1U, 0U);
                    }
                    EmitStackCleanup(out, discarded);
                    if (target.result_count != 0U && discarded != 0U) {
                        vb::StrRegisterToStack(out, 1U);
                    }
                    target.branches.push_back(out.size());
                    vb::Branch(out);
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

inline void InitializeLinearMemory(const ByteReader &br, CompiledModule &module) {
    const auto &memories = br.GetLinearMemories();
    const auto &segments = br.GetDataSegments();
    if (memories.empty()) {
        return;
    }

    auto memory = std::make_unique<LinearMemory>(memories[0]);
    const uint64_t byte_count = static_cast<uint64_t>(memory->initial) * Wasm_Page_Size;
    if (byte_count > memory->bytes.max_size()) {
        throw std::runtime_error("linear memory exceeds host allocation limits");
    }
    memory->bytes.assign(static_cast<size_t>(byte_count), 0U);
    memory->RefreshBounds();
    for (const DataSegment &segment : segments) {
        const size_t offset = segment.header.init;
        if (offset > memory->bytes.size() || segment.data.size() > memory->bytes.size() - offset) {
            throw std::runtime_error("data segment is out of bounds");
        }
        if (!segment.data.empty()) {
            std::copy(segment.data.begin(), segment.data.end(), memory->bytes.data() + offset);
        }
    }
    module.memory = std::move(memory);
}

inline void BuildJITModule(const ByteReader &br, CompiledModule &module) {
    module.functions = br.GetCompiledFunctions();
    module.types = br.GetFunctionTypes();
    // Native global accesses embed slot addresses, so initialize all storage before compilation.
    module.globals = br.GetGlobals();
    for (GlobalType &global : module.globals) {
        uint64_t value = 0U;
        if (global.val_type == WasmValueType::I32 && global.initial.opcode == vb::OPCode::I32_CONST) {
            value = static_cast<uint32_t>(global.initial.immediate);
        } else if (global.val_type == WasmValueType::I64 && global.initial.opcode == vb::OPCode::I64_CONST) {
            value = static_cast<uint64_t>(global.initial.immediate);
        } else {
            std::cout << "unsupported global type or initializer opcode " << static_cast<unsigned>(global.initial.opcode) << '\n';
            return;
        }
        if (global.mut > 1U) {
            std::cout << "invalid global mutability " << static_cast<unsigned>(global.mut) << '\n';
            return;
        }
        global.value = value;
    }
    // Bind function name
    const std::vector<ExpFunc> &exp = br.GetExportedFunctions();
    for (const ExpFunc &item : exp) {
        if (item.kind == 0U && item.idx < module.functions.size()) {
            module.functions[item.idx].name = item.name;
        }
    }

    // Bind element functions to the module elements
    module.elements.clear();
    const std::vector<uint32_t> &element_functions = br.GetElementFunctions();
    for (const auto &fun_idx : element_functions) {
        if (fun_idx >= module.functions.size()) {
            std::cout << "invalid element function index " << fun_idx << '\n';
        } else {
            module.elements.push_back(fun_idx);
        }
    }

    // Bind linear memory to the module
    InitializeLinearMemory(br, module);

    // Compile each Code-section body, then place that machine code at the JIT
    // entry selected by the same func_index the Export section stored.
    // Native calls embed entry-cell addresses, so this storage must not move during compilation.
    module.entries.clear();
    module.entries.resize(module.functions.size());
    std::vector<std::vector<uint8_t>> machine(module.functions.size());
    size_t bytes = Slot_Size;
    for (size_t i = 0; i < module.functions.size(); ++i) {
        machine[i] = CompileFunctionBody(i, module);
        // 16 Bits alignment
        bytes += (machine[i].size() + 15U) & ~15U;
    }
    if (!module.code.Allocate(bytes)) {
        std::cout << "failed to allocate JIT memory for " << module.file_name << '\n';
        return;
    }

    // Emit machine code for each compiled function and store the entry points in the module entries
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
    // Bind exported functions to the module exports
    for (const ExpFunc &item : exp) {
        if (item.kind == 0U && item.idx < module.entries.size()) {
            module.exports[item.name] = item.idx;
        }
    }

    // Mark JIT memory as executable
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

    BuildJITModule(br, module);

    return module;
}

// Initialize the trap environment with the given signal jump buffer.
inline void InitializeTrapEnv(sigjmp_buf *env_ptr) {
    g_wasm_trap_env = env_ptr;
}

// Clear the trap environment after handling the test case.
inline void ClearTrapEnv() {
    g_wasm_trap_env = nullptr;
}

inline bool RunAssert(const Module &module, CompiledModule &compiled) {
    // Install the Wasm trap signal handler to catch runtime traps
    // Save the previous SIGTRAP handler to restore it later
    struct sigaction previous_action = {};
    if (!InstallWasmTrapSignalHandler(previous_action)) {
        return false;
    }

    // Run all test functions in the module and check their results against the expected values.
    bool res = true;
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

        // Set up the trap environment for catching Wasm runtime traps
        sigjmp_buf env;
        InitializeTrapEnv(&env);

        const int trap_code = sigsetjmp(env, 1); // NOLINT(cert-err52-cpp)
        // If sigsetjmp returns 0, we are executing normally; otherwise, a trap occurred
        if (trap_code == 0) {
            const uint64_t result = jit.entry(slots.data());
            if (test.type == "assert_trap") {
                std::cout << "FAIL: " << test.act.field << " expected trap " << test.text << '\n';
                res = false;
                ClearTrapEnv();
                continue;
            }
            if (test.exp.args.size() == 0) {
                std::cout << "PASS: " << test.act.field << '\n';
                ClearTrapEnv();
                continue;
            } else {
                // Check the expected result against the actual result
                const uint64_t expected = test.exp.args[0].value;
                if (result == expected) {
                    std::cout << "PASS: " << test.act.field << " => " << result << '\n';
                } else {
                    std::cout << "FAIL: " << test.act.field << " got " << result << " expected " << expected << '\n';
                    res = false;
                }
            }
        } else {
            // Handle the case where a Wasm trap occurred
            const TrapCode expected_code = ExpectedTrapCode(test);
            if (test.type != "assert_trap" || expected_code == TrapCode::None || static_cast<int>(trap_code) != static_cast<int>(expected_code)) {
                std::cout << "FAIL: " << test.act.field << " trap code " << trap_code << " expected " << static_cast<int>(expected_code) << " ("
                          << test.text << ")\n";
                res = false;
            } else {
                std::cout << "PASS: " << test.act.field << " trapped " << test.text << '\n';
            }
        }

        ClearTrapEnv();
    }

    // Restore the previous SIGTRAP handler after running all assertions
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

    // Parse and compile each Wasm module into a JIT-ready format
    std::vector<CompiledModule> compiled;
    for (const Module &module : cmd.ls) {
        compiled.push_back(ParseWasm(module.file_name));
    }

    // Run assertions for each loaded Wasm module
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
    std::cout << "********************** Parsing json file ======> " << json_path << std::endl;
    const Commands cmd = ReadJson(json_path);
    return RunWasmCommands(cmd) ? 0 : 1;
}
