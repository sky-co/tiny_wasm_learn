#pragma once

#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "data_types.hpp"
#include "util.hpp"

class ByteReader {
  public:
    explicit ByteReader(const std::vector<uint8_t> &bytes) : bytes_(bytes), pos_(0) {
    }

    void ParseHeader() {
        if (ReadU8() != 0x00 || ReadU8() != 0x61 || ReadU8() != 0x73 || ReadU8() != 0x6d) {
            std::cout << "invalid wasm magic" << std::endl;
        } else {
            std::cout << "WASM_BINARY_MAGIC: 0061 736d" << std::endl;
        }

        if (ReadU8() != 0x01 || ReadU8() != 0x00 || ReadU8() != 0x00 || ReadU8() != 0x00) {
            std::cout << "unsupported wasm version" << std::endl;
        } else {
            std::cout << "WASM_BINARY_VERSION: 0100 0000" << std::endl;
        }
    }

    void ParseSections() {
        while (pos_ < bytes_.size()) {
            const SectionID section_id = static_cast<SectionID>(ReadU8());
            const uint32_t payload_size = ReadU32Leb128();
            const size_t section_end = pos_ + payload_size;
            std::cout << "section id = " << static_cast<unsigned>(section_id) << ", payload size = " << payload_size << '\n';

            switch (section_id) {
            case SectionID::SECTION_TYPE:
                ParseTypeSection(payload_size);
                break;
            case SectionID::SECTION_FUNCTION:
                ParseFunctionSection(payload_size);
                break;
            case SectionID::SECTION_TABLE:
                ParseTableSection(payload_size);
                break;
            case SectionID::SECTION_MEMORY:
                ParseMemorySection(payload_size);
                break;
            case SectionID::SECTION_GLOBAL:
                ParseGlobalSection(payload_size);
                break;
            case SectionID::SECTION_EXPORT:
                ParseExportSection(payload_size);
                break;
            case SectionID::SECTION_ELEMENT:
                ParseElementSection(payload_size);
                break;
            case SectionID::SECTION_CODE:
                ParseCodeSection(payload_size);
                break;
            case SectionID::SECTION_DATA:
                ParseDataSection(payload_size);
                break;
            default:
                SkipTo(section_end);
                break;
            }
        }
    }

    const std::vector<CompiledFunctions> &GetCompiledFunctions() const {
        return functions_;
    }

    const std::vector<FuncType> &GetFunctionTypes() const {
        return types_;
    }

    const std::vector<ExpFunc> &GetExportedFunctions() const {
        return exports_;
    }

    const std::vector<uint32_t> &GetElementFunctions() const {
        static const std::vector<uint32_t> empty_functions;
        if (element_segments_.empty()) {
            return empty_functions;
        }
        return element_segments_[0].functions_idx;
    }

    const std::vector<GlobalType> &GetGlobals() const {
        return globals_;
    }

    const std::vector<LinearMemory> &GetLinearMemories() const {
        return memories_;
    }

    const std::vector<DataSegment> &GetDataSegments() const {
        return segment_data_;
    }

  private:
    uint8_t ReadU8() {
        if (pos_ >= bytes_.size()) {
            return 0;
        }
        return bytes_[pos_++];
    }

    uint32_t ReadU32Leb128() {
        uint32_t result = 0;
        uint32_t shift = 0;
        uint32_t bits = 0;
        do {
            bits = ReadU8();
            result |= (bits & 0x7FU) << shift;
            shift += 7U;
        } while ((bits & 0x80U) != 0U);

        return result;
    }

    int64_t ReadSignedLeb128(uint32_t max_bits) {
        uint64_t result = 0;
        uint32_t shift = 0;
        uint8_t byte = 0;
        do {
            byte = ReadU8();
            result |= static_cast<uint64_t>(byte & 0x7FU) << shift;
            shift += 7U;
        } while ((byte & 0x80U) != 0U && shift < max_bits);
        if (shift < max_bits && (byte & 0x40U) != 0U) {
            result |= ~uint64_t{0} << shift;
        }
        return vb::bit_cast<int64_t>(result);
    }

    void SkipTo(size_t section_end) {
        while (pos_ < section_end && pos_ < bytes_.size()) {
            ReadU8();
        }
    }

    void ParseTypeSection(const uint32_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t type_nums = ReadU32Leb128();
        std::cout << "Type nums: " << type_nums << '\n';
        types_.clear();
        for (uint32_t i = 0; i < type_nums; ++i) {
            FuncType func_type;
            if (ReadU8() == 0x60) {
                const uint32_t param_count = ReadU32Leb128();
                for (uint32_t param = 0; param < param_count; ++param) {
                    func_type.params.push_back(static_cast<WasmValueType>(ReadU8()));
                }
                const uint32_t result_count = ReadU32Leb128();
                for (uint32_t result = 0; result < result_count; ++result) {
                    func_type.results.push_back(static_cast<WasmValueType>(ReadU8()));
                }
            }
            types_.push_back(func_type);
            std::cout << "  type " << i << " params " << func_type.params.size() << " results " << func_type.results.size() << '\n';
        }
        SkipTo(section_end);
    }

    void ParseMemorySection(const uint32_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t memory_nums = ReadU32Leb128();
        std::cout << "Memory nums: " << memory_nums << '\n';
        for (uint32_t i = 0; i < memory_nums; ++i) {
            // Parse memory limits
            LinearMemory mem;
            mem.flags = ReadU8();
            mem.initial = ReadU8();
            if ((static_cast<uint32_t>(mem.flags) & 0x1U) != 0U) {
                mem.max_pages = ReadU8();
            }
            memories_.push_back(mem);
            std::cout << "  memory " << i << " initial " << mem.initial << '\n';
        }

        SkipTo(section_end);
    }

    void ParseFunctionSection(const uint32_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t func_nums = ReadU32Leb128();
        functions_.assign(func_nums, CompiledFunctions{});
        std::cout << "Function nums: " << func_nums << '\n';
        for (uint32_t i = 0; i < func_nums; ++i) {
            const uint32_t type_index = ReadU32Leb128();
            if (type_index < types_.size()) {
                functions_[i].params = types_[type_index].params;
                functions_[i].results = types_[type_index].results;
                functions_[i].type_index = type_index;
            }
        }

        SkipTo(section_end);
    }

    void ParseExportSection(const uint32_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t export_nums = ReadU32Leb128();
        std::cout << "Export nums: " << export_nums << '\n';

        for (uint32_t i = 0; i < export_nums; ++i) {
            const uint32_t name_len = ReadU32Leb128();
            std::string name;
            name.reserve(name_len);
            for (uint32_t n = 0; n < name_len; ++n) {
                name += static_cast<char>(ReadU8());
            }

            ExpFunc exp;
            exp.name = name;
            exp.kind = ReadU32Leb128();
            exp.idx = ReadU32Leb128();
            std::cout << "  export " << exp.name << " kind " << static_cast<unsigned>(exp.kind) << " func " << exp.idx << '\n';
            exports_.push_back(exp);
        }

        SkipTo(section_end);
    }

    void ParseGlobalSection(const uint32_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t global_nums = ReadU32Leb128();
        std::cout << "Global nums: " << global_nums << '\n';

        for (uint32_t i = 0; i < global_nums; ++i) {
            // Parse global type
            GlobalType gt;
            gt.val_type = static_cast<WasmValueType>(ReadU8());
            gt.mut = ReadU8();
            std::cout << "  global " << i << " type " << static_cast<unsigned>(gt.val_type) << " mut " << static_cast<unsigned>(gt.mut) << '\n';
            Instruction initial;
            initial.opcode = static_cast<vb::OPCode>(ReadU8());
            if (initial.opcode == vb::OPCode::I32_CONST) {
                initial.immediate = ReadSignedLeb128(32U);
            } else if (initial.opcode == vb::OPCode::I64_CONST) {
                initial.immediate = ReadSignedLeb128(64U);
            } else {
                std::cout << "unsupported global init opcode " << static_cast<unsigned>(initial.opcode) << '\n';
            }
            gt.initial = initial;
            if (static_cast<vb::OPCode>(ReadU8()) != vb::OPCode::END) {
                std::cout << "invalid global init expr terminator" << '\n';
                return;
            }
            globals_.push_back(gt);
        }
        SkipTo(section_end);
    }

    void ParseCodeSection(const uint32_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t func_nums = ReadU32Leb128();
        std::cout << "Function nums: " << func_nums << '\n';

        for (uint32_t i = 0; i < func_nums; ++i) {
            const uint32_t body_size = ReadU32Leb128();
            const size_t body_end = pos_ + body_size;
            // 声明组的个数
            const uint32_t local_groups = ReadU32Leb128();
            uint32_t local_count = 0;
            for (uint32_t group = 0; group < local_groups; ++group) {
                // 一组有几个 local
                const uint32_t group_count = ReadU32Leb128();
                std::ignore = ReadU8();
                local_count += group_count;
            }

            functions_[i].decl_cnt = local_count;
            std::cout << "  func " << i << " locals " << local_count << " ops";
            uint32_t block_depth = 0U;
            while (pos_ < body_end && pos_ < bytes_.size()) {
                const vb::OPCode opcode = static_cast<vb::OPCode>(ReadU8());
                Instruction instr;
                instr.opcode = opcode;
                if (opcode == vb::OPCode::LOCAL_GET || opcode == vb::OPCode::LOCAL_SET || opcode == vb::OPCode::LOCAL_TEE) {
                    instr.index = ReadU32Leb128();
                } else if (opcode == vb::OPCode::CALL) {
                    instr.index = ReadU32Leb128();
                    std::cout << " Call opcode " << static_cast<unsigned>(opcode) << " idx " << instr.index;
                } else if (opcode == vb::OPCode::CALL_INDIRECT) {
                    instr.index = ReadU32Leb128(); // signature index(type index)
                    instr.immediate = ReadU8();    // table index for call_indirect
                    std::cout << " Call_Indirect opcode " << static_cast<unsigned>(opcode) << " signature idx " << instr.index << " table idx "
                              << instr.immediate;
                } else if (opcode == vb::OPCode::GLOBAL_GET || opcode == vb::OPCode::GLOBAL_SET) {
                    instr.index = ReadU32Leb128();
                } else if (opcode == vb::OPCode::I32_CONST) {
                    instr.immediate = ReadSignedLeb128(32U);
                } else if (opcode == vb::OPCode::I64_CONST) {
                    instr.immediate = ReadSignedLeb128(64U);
                } else if (opcode == vb::OPCode::I32_ADD) {
                    // i32.add
                    std::cout << " I32.Add opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_ADD) {
                    // i64.add
                    std::cout << " I64.Add opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_SUB) {
                    // i32.sub
                    std::cout << " I32.Sub opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_SUB) {
                    // i64.sub
                    std::cout << " I64.Sub opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_MUL) {
                    // i32.mul
                    std::cout << " I32.Mul opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_MUL) {
                    // i64.mul
                    std::cout << " I64.Mul opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_DIV_S) {
                    // i32.div_s
                    std::cout << " I32.Div_S opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_DIV_U) {
                    // i32.div_u
                    std::cout << " I32.Div_U opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_DIV_S) {
                    // i64.div_s
                    std::cout << " I64.Div_S opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_DIV_U) {
                    // i64.div_u
                    std::cout << " I64.Div_U opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::IF) {
                    std::cout << " If opcode " << static_cast<unsigned>(opcode);
                    // Ox40 indicates an empty block type in WebAssembly
                    instr.immediate = static_cast<int8_t>(ReadU8());
                    ++block_depth;
                    std::cout << " if-type " << static_cast<int32_t>(instr.immediate);
                } else if (opcode == vb::OPCode::ELSE) {
                    std::cout << " ELSE opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_LT_S) {
                    std::cout << " I32.Lt_S opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_LT_S) {
                    std::cout << " I64.Lt_S opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_GE_S) {
                    std::cout << " I32.Ge_S opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_GE_S) {
                    std::cout << " I64.Ge_S opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_LE_U) {
                    std::cout << " I32.Le_U opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_LE_U) {
                    std::cout << " I64.Le_U opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_CTZ) {
                    std::cout << " I32.Ctz opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_CTZ) {
                    std::cout << " I64.Ctz opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_EQZ) {
                    std::cout << " I32.Eqz opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_EQZ) {
                    std::cout << " I64.Eqz opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_EQ) {
                    std::cout << " I32.Eq opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I64_GT_U) {
                    std::cout << " I64.Gt_U opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_NE || opcode == vb::OPCode::I32_GE_U || opcode == vb::OPCode::I32_LE_S ||
                           opcode == vb::OPCode::I32_CLZ) {
                    std::cout << " I32 opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::MEMORY_SIZE || opcode == vb::OPCode::MEMORY_GROW) {
                    instr.index = ReadU32Leb128(); // memidx for memory instructions
                    if (instr.index != 0U) {
                        throw std::runtime_error("unsupported memory index");
                    }
                    std::cout << " Memory opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::I32_LOAD || opcode == vb::OPCode::I32_LOAD8_S || opcode == vb::OPCode::I32_LOAD8_U ||
                           opcode == vb::OPCode::I32_STORE || opcode == vb::OPCode::I32_STORE8 || opcode == vb::OPCode::I32_STORE16) {
                    const uint32_t alignment = ReadU32Leb128();
                    const uint32_t natural_alignment = (opcode == vb::OPCode::I32_LOAD || opcode == vb::OPCode::I32_STORE) ? 2U
                                                       : (opcode == vb::OPCode::I32_STORE16)                               ? 1U
                                                                                                                           : 0U;
                    if (alignment > natural_alignment) {
                        throw std::runtime_error("invalid memory access alignment");
                    }
                    instr.immediate = ReadU32Leb128();
                    std::cout << " Memory access opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::LOOP) {
                    const int8_t loop_type = static_cast<int8_t>(ReadU8());
                    std::cout << " Loop opcode " << static_cast<unsigned>(opcode);
                    instr.immediate = loop_type;
                    ++block_depth;
                    std::cout << " loop-type " << static_cast<int32_t>(loop_type);
                } else if (opcode == vb::OPCode::BLOCK) {
                    std::cout << " Block opcode " << static_cast<unsigned>(opcode);
                    const int8_t block_type = static_cast<int8_t>(ReadU8());
                    instr.immediate = block_type;
                    ++block_depth;
                    std::cout << " block-type " << static_cast<int32_t>(block_type);
                } else if (opcode == vb::OPCode::BR) {
                    instr.index = ReadU32Leb128();
                    std::cout << " Br opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::BR_IF) {
                    instr.index = ReadU32Leb128();
                    std::cout << " Br_If opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::DROP) {
                    std::cout << " Drop opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::BR_TABLE) {
                    std::cout << " Br_Table opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::NOP) {
                    std::cout << " Nop opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::RETURN) {
                    std::cout << " Return opcode " << static_cast<unsigned>(opcode);
                } else if (opcode == vb::OPCode::END) {
                    std::cout << " End opcode " << static_cast<unsigned>(opcode);
                } else {
                    std::cout << " Unsupported opcode " << static_cast<unsigned>(opcode);
                    break;
                }
                functions_[i].body.push_back(instr);
                std::cout << ' ' << "0x" << std::hex << std::setfill('0') << std::setw(2) << static_cast<unsigned>(opcode) << std::dec;
                if (opcode == vb::OPCode::END) {
                    if (block_depth == 0U) {
                        break;
                    }
                    --block_depth;
                }
            }
            std::cout << '\n';
            SkipTo(body_end);
        }

        SkipTo(section_end);
    }

    void ParseTableSection(size_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t tbl_nums = ReadU32Leb128();
        std::cout << "Table nums: " << tbl_nums << '\n';
        for (uint32_t i = 0; i < tbl_nums; ++i) {
            // Parse each table entry here
            Table tbl;
            tbl.tbl_kind = ReadU8();
            tbl.flags = ReadU8();
            tbl.ini = ReadU32Leb128();
            // tbl.max = ReadU32Leb128();
            tables_.push_back(tbl);
        }

        SkipTo(section_end);
    }

    void ParseElementSection(size_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t segments_nums = ReadU32Leb128();
        std::cout << "Element segments nums: " << segments_nums << '\n';
        for (uint32_t i = 0; i < segments_nums; ++i) {
            ElementSegment seg;
            seg.header.flags = ReadU8();
            seg.header.type = ReadU8();
            seg.header.init = ReadU8();
            std::ignore = ReadU32Leb128(); // end

            const uint32_t elems_num = ReadU32Leb128();
            seg.functions_idx.assign(elems_num, seg.header.init);
            for (uint32_t idx = 0; idx < elems_num; ++idx) {
                seg.functions_idx[idx] = ReadU32Leb128();
            }
            element_segments_.push_back(seg);
        }

        SkipTo(section_end);
    }

    void ParseDataSection(size_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t data_segments_nums = ReadU32Leb128();
        std::cout << "Data segments nums: " << data_segments_nums << '\n';
        for (uint32_t i = 0; i < data_segments_nums; ++i) {
            DataSegment seg_data;
            seg_data.header.flags = ReadU8();
            seg_data.header.type = ReadU8();
            seg_data.header.init = ReadU8();
            std::ignore = ReadU32Leb128(); // end
            const uint32_t data_size = ReadU32Leb128();
            seg_data.data.assign(data_size, 0);
            for (uint32_t j = 0; j < data_size; ++j) {
                seg_data.data[j] = ReadU8();
            }
            segment_data_.push_back(seg_data);
        }

        SkipTo(section_end);
    }

    void ParseDataCountSection(size_t payload_size) {
        const size_t section_end = pos_ + payload_size;
        const uint32_t data_count = ReadU32Leb128();
        std::cout << "Data count: " << data_count << '\n';

        SkipTo(section_end);
    }

  private:
    std::vector<uint8_t> bytes_;
    size_t pos_;

    std::vector<FuncType> types_;
    std::vector<CompiledFunctions> functions_;
    std::vector<ExpFunc> exports_;
    std::vector<Table> tables_;
    std::vector<ElementSegment> element_segments_;
    std::vector<GlobalType> globals_;
    std::vector<LinearMemory> memories_;
    std::vector<DataSegment> segment_data_;
};
