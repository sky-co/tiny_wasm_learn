#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "OPCode.hpp"
#include "executable_buffer.hpp"

constexpr size_t Max_Chunk_Size = 255U;
constexpr size_t Slot_Size = 16U;
constexpr uint64_t Wasm_Page_Size = 65536U;

struct Argument {
    std::string type;
    unsigned long long value{}; // NOLINT(google-runtime-int)
};

struct Action {
    std::string type;
    std::string field;
    std::vector<Argument> args;
};

struct Expected {
    std::vector<Argument> args;
};

struct Function {
    std::string type;
    Action act;
    Expected exp;
    std::string text;
};

struct Module {
    std::string file_name;
    std::vector<Function> fun;
};

struct Commands {
    std::vector<Module> ls;
};

enum class WasmValueType : uint8_t {
    I32 = 0x7FU,
    I64 = 0x7EU,
};

struct FuncType {
    std::vector<WasmValueType> params;
    std::vector<WasmValueType> results;
};

struct ExpFunc {
    std::string name;
    uint32_t kind = 0;
    uint32_t idx = 0;
};

struct Table {
    uint8_t tbl_kind = 0;
    uint8_t flags = 0;
    uint32_t ini = 0;
    // uint32_t max = 0;
};

struct SegmentHeader {
    uint8_t flags = 0;
    uint8_t type = 0;
    uint8_t init = 0;
};

struct ElementSegment {
    SegmentHeader header;
    std::vector<uint32_t> functions_idx;
};

struct Instruction {
    vb::OPCode opcode = vb::OPCode::UNREACHABLE;
    uint32_t index = 0;
    int64_t immediate = 0;
};

struct GlobalType {
    WasmValueType val_type{};
    uint8_t mut = 0U;
    Instruction initial; // initial expression for the global variable
    uint64_t value = 0U; // current value, initialized when building the module
};

struct DataSegment {
    SegmentHeader header;
    std::vector<uint8_t> data;
};

// struct Memory {
//     uint8_t flags = 0;
//     uint8_t initial = 0;
// };

struct LinearMemory {
    uint8_t flags = 0;
    uint8_t initial = 0;
    std::optional<uint32_t> max_pages = std::nullopt;
    std::vector<uint8_t> bytes;
    // JIT accesses these stable cells instead of embedding a reallocatable buffer address.
    uint8_t *base = nullptr;
    uint64_t byte_size = 0;

    void RefreshBounds() {
        base = bytes.data();
        byte_size = bytes.size();
    }
};

struct CompiledFunctions {
    std::string name;
    uint32_t decl_cnt = 0;
    uint32_t type_index = 0;
    std::vector<WasmValueType> params;
    std::vector<WasmValueType> results;
    std::vector<Instruction> body;
};

struct ControlContext {
    vb::OPCode opcode;
    size_t stack_depth;
    size_t result_count;
    size_t branch_to_else_or_end;
    size_t branch_to_end;
    size_t loop_head_pos;
    std::vector<size_t> branches;
};

// The machine-code ABI is uniform: arguments and locals occupy 64-bit slots.
// JitFunc retains the Wasm signature so i32 and i64 calls are marshalled correctly.
using JitEntry = uint64_t (*)(uint64_t *slots);

struct JitFunc {
    std::vector<WasmValueType> params;  // function parameters
    std::vector<WasmValueType> results; // function results
    uint32_t slot_count = 0;            // number of 64-bit slots required for parameters and locals
    JitEntry entry = nullptr;           // JIT entry
};

struct CompiledModule {
    std::string file_name;                             // source file name
    std::vector<FuncType> types;                       // signatures from the Type section
    std::vector<CompiledFunctions> functions;          // compiled functions
    std::vector<JitFunc> entries;                      // JIT compiled function entries
    std::unordered_map<std::string, uint32_t> exports; // <export name, function index>
    std::vector<uint32_t> elements;                    // <function index>
    std::vector<GlobalType> globals;                   // global definitions and runtime values
    ExecutableBuffer code;                             // machine code buffer for JIT compiled functions
    std::unique_ptr<LinearMemory> memory;              // linear memory instance, nullptr if not present
};

enum class SectionID : uint16_t {
    SECTION_CUSTOM = 0x00,
    SECTION_TYPE = 0x01,
    SECTION_FUNCTION = 0x03,
    SECTION_TABLE = 0x04,
    SECTION_MEMORY = 0x05,
    SECTION_GLOBAL = 0x06,
    SECTION_EXPORT = 0x07,
    SECTION_ELEMENT = 0x09,
    SECTION_CODE = 0x0A,
    SECTION_DATA = 0x0B
};

enum class CondCode : uint16_t {
    NE = 0x0000,
    EQ = 0x0001,
    CC = 0x0010,
    CS = 0x0011,
    PL = 0x0100,
    MI = 0x0101,
    VC = 0x0110,
    VS = 0x0111,
    LS = 0x1000,
    HI = 0x1001,
    LT = 0x1010,
    GE = 0x1011,
    LE = 0x1100,
    GT = 0x1101,
};

enum class TrapCode : int {
    None = 0,
    IntegerDivideByZero = 1,
    IntegerOverflow = 2,
    TableOutOfBounds = 3,
    TypeMismatch = 4,
    MemoryOutOfBounds = 5,
    StackOverflow = 6,
    Unreachable = 7
};
