#include "nox/bytecode.hpp"

#include <algorithm>
#include <format>
#include <stdexcept>

namespace nox {

namespace {

std::string format_constant(const ConstantValue& c) {
    if (std::holds_alternative<std::int64_t>(c)) {
        return std::to_string(std::get<std::int64_t>(c));
    }
    if (std::holds_alternative<double>(c)) {
        return std::format("{:g}", std::get<double>(c));
    }
    return std::format("\"{}\"", std::get<std::string>(c));
}

std::string_view builtin_name(BuiltinId id) noexcept {
    switch (id) {
        case BuiltinId::Print: return "print";
        case BuiltinId::Str: return "str";
        case BuiltinId::Int: return "int";
        case BuiltinId::Float: return "float";
        case BuiltinId::Len: return "len";
        case BuiltinId::Abs: return "abs";
        case BuiltinId::Min: return "min";
        case BuiltinId::Max: return "max";
        case BuiltinId::Sqrt: return "sqrt";
        case BuiltinId::Sin: return "sin";
        case BuiltinId::Cos: return "cos";
        case BuiltinId::Tan: return "tan";
        case BuiltinId::Floor: return "floor";
        case BuiltinId::Ceil: return "ceil";
        case BuiltinId::Round: return "round";
        case BuiltinId::Pow: return "pow";
        case BuiltinId::Clamp: return "clamp";
        case BuiltinId::Lerp: return "lerp";
        case BuiltinId::ClockMs: return "clock_ms";
        case BuiltinId::Asin: return "asin";
        case BuiltinId::Acos: return "acos";
        case BuiltinId::Atan2: return "atan2";
        case BuiltinId::Sign: return "sign";
        case BuiltinId::MoveToward: return "move_toward";
        case BuiltinId::Smoothstep: return "smoothstep";
        case BuiltinId::DegToRad: return "deg_to_rad";
        case BuiltinId::RadToDeg: return "rad_to_deg";
        case BuiltinId::RandFloat: return "rand_float";
        case BuiltinId::RandInt: return "rand_int";
        case BuiltinId::ToJson: return "to_json";
        case BuiltinId::SeedRand: return "seed_rand";
        case BuiltinId::FormatVal: return "format_val";
    }
    return "<builtin>";
}

} // namespace

void BytecodeChunk::emit_op(OpCode op, SourceSpan span) {
    code.push_back(static_cast<std::uint8_t>(op));
    spans.push_back(span);
}

void BytecodeChunk::emit_u8(std::uint8_t byte, SourceSpan span) {
    code.push_back(byte);
    spans.push_back(span);
}

void BytecodeChunk::emit_u16(std::uint16_t value, SourceSpan span) {
    emit_u8(static_cast<std::uint8_t>((value >> 8) & 0xFF), span);
    emit_u8(static_cast<std::uint8_t>(value & 0xFF), span);
}

std::uint16_t BytecodeChunk::add_constant(ConstantValue value) {
    for (std::size_t i = 0; i < constants.size(); ++i) {
        if (constants[i] == value) {
            return static_cast<std::uint16_t>(i);
        }
    }
    if (constants.size() >= 65535) {
        throw std::runtime_error("too many constants in bytecode chunk (limit 65535)");
    }
    constants.push_back(std::move(value));
    return static_cast<std::uint16_t>(constants.size() - 1);
}

std::size_t BytecodeChunk::emit_jump(OpCode op, SourceSpan span) {
    emit_op(op, span);
    const std::size_t operand_offset = code.size();
    emit_u16(0xFFFF, span);
    return operand_offset;
}

void BytecodeChunk::patch_jump(std::size_t operand_offset, std::uint16_t target_ip) {
    code[operand_offset] = static_cast<std::uint8_t>((target_ip >> 8) & 0xFF);
    code[operand_offset + 1] = static_cast<std::uint8_t>(target_ip & 0xFF);
}

std::uint16_t BytecodeChunk::read_u16(std::size_t offset) const noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(code[offset]) << 8) | static_cast<std::uint16_t>(code[offset + 1])
    );
}

std::string_view opcode_name(OpCode op) noexcept {
    switch (op) {
        case OpCode::Constant: return "CONSTANT";
        case OpCode::Void: return "VOID";
        case OpCode::True: return "TRUE";
        case OpCode::False: return "FALSE";
        case OpCode::Pop: return "POP";
        case OpCode::Dup: return "DUP";
        case OpCode::GetLocal: return "GET_LOCAL";
        case OpCode::SetLocal: return "SET_LOCAL";
        case OpCode::DefineGlobal: return "DEFINE_GLOBAL";
        case OpCode::GetGlobal: return "GET_GLOBAL";
        case OpCode::SetGlobal: return "SET_GLOBAL";
        case OpCode::Add: return "ADD";
        case OpCode::Sub: return "SUB";
        case OpCode::Mul: return "MUL";
        case OpCode::Div: return "DIV";
        case OpCode::Mod: return "MOD";
        case OpCode::Negate: return "NEGATE";
        case OpCode::Not: return "NOT";
        case OpCode::Equal: return "EQUAL";
        case OpCode::NotEqual: return "NOT_EQUAL";
        case OpCode::Less: return "LESS";
        case OpCode::LessEqual: return "LESS_EQUAL";
        case OpCode::Greater: return "GREATER";
        case OpCode::GreaterEqual: return "GREATER_EQUAL";
        case OpCode::Jump: return "JUMP";
        case OpCode::JumpIfFalse: return "JUMP_IF_FALSE";
        case OpCode::JumpIfTrue: return "JUMP_IF_TRUE";
        case OpCode::JumpIfFalsePop: return "JUMP_IF_FALSE_POP";
        case OpCode::Call: return "CALL";
        case OpCode::CallMethod: return "CALL_METHOD";
        case OpCode::CallBuiltin: return "CALL_BUILTIN";
        case OpCode::Return: return "RETURN";
        case OpCode::Construct: return "CONSTRUCT";
        case OpCode::CloneIfStruct: return "CLONE_IF_STRUCT";
        case OpCode::GetField: return "GET_FIELD";
        case OpCode::SetField: return "SET_FIELD";
        case OpCode::CoerceFloat: return "COERCE_FLOAT";
        case OpCode::PushFailHandler: return "PUSH_FAIL_HANDLER";
        case OpCode::PopFailHandler: return "POP_FAIL_HANDLER";
        case OpCode::FailIfFalse: return "FAIL_IF_FALSE";
        case OpCode::Sleep: return "SLEEP";
        case OpCode::EmitSignal: return "EMIT_SIGNAL";
        case OpCode::AwaitSignal: return "AWAIT_SIGNAL";
        case OpCode::Spawn: return "SPAWN";
        case OpCode::JoinConcurrency: return "JOIN_CONCURRENCY";
        case OpCode::MakeList: return "MAKE_LIST";
        case OpCode::MakeMap: return "MAKE_MAP";
        case OpCode::GetIndex: return "GET_INDEX";
        case OpCode::SetIndex: return "SET_INDEX";
        case OpCode::ListLen: return "LIST_LEN";
        case OpCode::ListPush: return "LIST_PUSH";
        case OpCode::ListPop: return "LIST_POP";
        case OpCode::MapGet: return "MAP_GET";
        case OpCode::MapHas: return "MAP_HAS";
        case OpCode::MapRemove: return "MAP_REMOVE";
        case OpCode::MakeEnum: return "MAKE_ENUM";
        case OpCode::ConstNum: return "CONST_NUM";
        case OpCode::GetLocal0: return "GET_LOCAL_0";
        case OpCode::GetLocal1: return "GET_LOCAL_1";
        case OpCode::GetLocal2: return "GET_LOCAL_2";
        case OpCode::GetLocal3: return "GET_LOCAL_3";
        case OpCode::GetLocalByte: return "GET_LOCAL_B";
        case OpCode::SetLocalByte: return "SET_LOCAL_B";
        case OpCode::SetLocalPopByte: return "SET_LOCAL_POP";
        case OpCode::IncLocalInt: return "INC_LOCAL_INT";
        case OpCode::AddLocalConstInt: return "ADD_LOCAL_IMM";
        case OpCode::SubLocalConstInt: return "SUB_LOCAL_IMM";
        case OpCode::GetSelfField: return "GET_SELF_FIELD";
        case OpCode::LessLocalConstJumpFalse: return "LT_LOC_CONST_JF";
        case OpCode::LessEqualLocalConstJumpFalse: return "LE_LOC_CONST_JF";
        case OpCode::LessLocalLocalJumpFalse: return "LT_LOC_LOC_JF";
        case OpCode::None: return "NONE";
        case OpCode::FailIfNone: return "FAIL_IF_NONE";
        case OpCode::JumpIfNone: return "JUMP_IF_NONE";
        case OpCode::JumpIfNotNone: return "JUMP_IF_NOT_NONE";
        case OpCode::PushDefer: return "PUSH_DEFER";
        case OpCode::RunDefers: return "RUN_DEFERS";
        case OpCode::MakeClosure: return "MAKE_CLOSURE";
        case OpCode::CallValue: return "CALL_VALUE";
        case OpCode::ConnectSignal: return "CONNECT_SIGNAL";
        case OpCode::Branch: return "BRANCH";
        case OpCode::MakeEnumPayload: return "MAKE_ENUM_PAYLOAD";
        case OpCode::GetEnumTag: return "GET_ENUM_TAG";
        case OpCode::GetEnumField: return "GET_ENUM_FIELD";
        case OpCode::MakeWeak: return "MAKE_WEAK";
        case OpCode::GetLocalField: return "GET_LOCAL_FIELD";
        case OpCode::SetSelfField: return "SET_SELF_FIELD";
        case OpCode::ListIterNext: return "LIST_ITER_NEXT";
        case OpCode::FromJson: return "FROM_JSON";
    }
    return "UNKNOWN";
}

std::string disassemble_chunk(const BytecodeChunk& chunk, std::string_view label) {
    std::string out = std::format("== {} ==\n", label);
    std::size_t ip = 0;

    while (ip < chunk.code.size()) {
        const auto op = static_cast<OpCode>(chunk.code[ip]);
        const std::size_t start_ip = ip++;
        const std::string_view name = opcode_name(op);

        switch (op) {
            case OpCode::Constant:
            case OpCode::ConstNum:
            case OpCode::DefineGlobal:
            case OpCode::GetGlobal:
            case OpCode::SetGlobal:
            case OpCode::GetField:
            case OpCode::SetField:
            case OpCode::GetSelfField:
            case OpCode::SetSelfField:
            case OpCode::FromJson:
            case OpCode::AwaitSignal:
            case OpCode::ConnectSignal: {
                const std::uint16_t idx = chunk.read_u16(ip);
                ip += 2;
                out += std::format(
                    "{:04}  {:<18} {:>4}  ({})\n",
                    start_ip, name, idx, format_constant(chunk.constants[idx])
                );
                break;
            }
            case OpCode::GetLocal:
            case OpCode::SetLocal:
            case OpCode::MakeList:
            case OpCode::MakeMap: {
                const std::uint16_t slot = chunk.read_u16(ip);
                ip += 2;
                out += std::format("{:04}  {:<18} {}\n", start_ip, name, slot);
                break;
            }
            case OpCode::MakeEnum: {
                const std::uint16_t eidx = chunk.read_u16(ip); ip += 2;
                const std::uint16_t vidx = chunk.read_u16(ip); ip += 2;
                const std::uint16_t tag = chunk.read_u16(ip); ip += 2;
                out += std::format(
                    "{:04}  {:<18} {}::{} (tag={})\n",
                    start_ip, name,
                    format_constant(chunk.constants[eidx]),
                    format_constant(chunk.constants[vidx]),
                    tag
                );
                break;
            }
            case OpCode::Jump:
            case OpCode::JumpIfFalse:
            case OpCode::JumpIfTrue:
            case OpCode::JumpIfFalsePop:
            case OpCode::JumpIfNone:
            case OpCode::JumpIfNotNone:
            case OpCode::PushFailHandler: {
                const std::uint16_t target = chunk.read_u16(ip);
                ip += 2;
                out += std::format("{:04}  {:<18} -> {:04}\n", start_ip, name, target);
                break;
            }
            case OpCode::Call:
            case OpCode::CallMethod:
            case OpCode::Construct:
            case OpCode::EmitSignal:
            case OpCode::Spawn:
            case OpCode::Branch:
            case OpCode::MakeClosure: {
                const std::uint16_t name_idx = chunk.read_u16(ip);
                ip += 2;
                const std::uint8_t argc = chunk.code[ip++];
                out += std::format(
                    "{:04}  {:<18} {} (argc={})\n",
                    start_ip, name, format_constant(chunk.constants[name_idx]), argc
                );
                break;
            }
            case OpCode::JoinConcurrency: {
                const std::uint8_t mode = chunk.code[ip++];
                const std::uint8_t branch_count = chunk.code[ip++];
                const std::uint8_t cap_count = chunk.code[ip++];
                out += std::format(
                    "{:04}  {:<18} {} branches={} captures={} [",
                    start_ip, name, mode == 0 ? "RACE" : (mode == 1 ? "SYNC" : "RUSH"), branch_count, cap_count
                );
                for (std::uint8_t b = 0; b < branch_count; ++b) {
                    if (b > 0) out += ", ";
                    const std::uint16_t fn_idx = chunk.read_u16(ip);
                    ip += 2;
                    out += format_constant(chunk.constants[fn_idx]);
                }
                out += "]\n";
                break;
            }
            case OpCode::CallBuiltin: {
                const auto bid = static_cast<BuiltinId>(chunk.code[ip++]);
                const std::uint8_t argc = chunk.code[ip++];
                out += std::format("{:04}  {:<18} {} (argc={})\n", start_ip, name, builtin_name(bid), argc);
                break;
            }
            case OpCode::PushDefer: {
                const std::uint16_t fn_idx = chunk.read_u16(ip);
                ip += 2;
                const std::uint8_t cap = chunk.code[ip++];
                const std::uint8_t sd = chunk.code[ip++];
                out += std::format(
                    "{:04}  {:<18} {} (captures={}, scope={})\n",
                    start_ip, name, format_constant(chunk.constants[fn_idx]), cap, sd
                );
                break;
            }
            case OpCode::MakeEnumPayload: {
                const std::uint16_t eidx = chunk.read_u16(ip); ip += 2;
                const std::uint16_t vidx = chunk.read_u16(ip); ip += 2;
                const std::uint16_t tag = chunk.read_u16(ip); ip += 2;
                const std::uint8_t argc = chunk.code[ip++];
                out += std::format(
                    "{:04}  {:<18} {}::{} (tag={}, argc={})\n",
                    start_ip, name,
                    format_constant(chunk.constants[eidx]),
                    format_constant(chunk.constants[vidx]),
                    tag, argc
                );
                break;
            }
            case OpCode::GetLocalByte:
            case OpCode::SetLocalByte:
            case OpCode::SetLocalPopByte:
            case OpCode::IncLocalInt:
            case OpCode::RunDefers:
            case OpCode::CallValue:
            case OpCode::GetEnumField: {
                const std::uint8_t slot = chunk.code[ip++];
                out += std::format("{:04}  {:<18} slot={}\n", start_ip, name, slot);
                break;
            }
            case OpCode::AddLocalConstInt:
            case OpCode::SubLocalConstInt: {
                const std::uint8_t slot = chunk.code[ip++];
                const std::uint8_t imm = chunk.code[ip++];
                out += std::format("{:04}  {:<18} slot={} imm={}\n", start_ip, name, slot, imm);
                break;
            }
            case OpCode::LessLocalConstJumpFalse:
            case OpCode::LessEqualLocalConstJumpFalse: {
                const std::uint8_t slot = chunk.code[ip++];
                const std::uint16_t cidx = chunk.read_u16(ip); ip += 2;
                const std::uint16_t target = chunk.read_u16(ip); ip += 2;
                out += std::format("{:04}  {:<18} slot={} {} -> {:04}\n", start_ip, name, slot, format_constant(chunk.constants[cidx]), target);
                break;
            }
            case OpCode::LessLocalLocalJumpFalse: {
                const std::uint8_t a = chunk.code[ip++];
                const std::uint8_t b = chunk.code[ip++];
                const std::uint16_t target = chunk.read_u16(ip); ip += 2;
                out += std::format("{:04}  {:<18} slot={} slot={} -> {:04}\n", start_ip, name, a, b, target);
                break;
            }
            case OpCode::GetLocalField: {
                const std::uint8_t slot = chunk.code[ip++];
                const std::uint16_t fidx = chunk.read_u16(ip); ip += 2;
                out += std::format("{:04}  {:<18} slot={} ({})\n", start_ip, name, slot, format_constant(chunk.constants[fidx]));
                break;
            }
            case OpCode::ListIterNext: {
                const std::uint8_t ls = chunk.code[ip++];
                const std::uint8_t is = chunk.code[ip++];
                const std::uint8_t vs = chunk.code[ip++];
                const std::uint16_t target = chunk.read_u16(ip); ip += 2;
                out += std::format("{:04}  {:<18} list={} idx={} var={} -> {:04}\n", start_ip, name, ls, is, vs, target);
                break;
            }
            default:
                out += std::format("{:04}  {}\n", start_ip, name);
                break;
        }
    }

    return out;
}

std::string disassemble_module(const CompiledModule& module) {
    std::string out;
    if (!module.top_level.chunk.code.empty()) {
        out += disassemble_chunk(module.top_level.chunk, "<top_level>");
        out += "\n";
    }

    // Sort names for deterministic disassembly output
    std::vector<std::string> fn_names;
    fn_names.reserve(module.functions.size());
    for (const auto& [name, _] : module.functions) {
        fn_names.push_back(name);
    }
    std::sort(fn_names.begin(), fn_names.end());
    for (const auto& name : fn_names) {
        out += disassemble_chunk(module.functions.at(name).chunk, std::format("func {}", name));
        out += "\n";
    }

    std::vector<std::string> type_names;
    type_names.reserve(module.types.size());
    for (const auto& [name, _] : module.types) {
        type_names.push_back(name);
    }
    std::sort(type_names.begin(), type_names.end());
    for (const auto& tname : type_names) {
        const auto& ctype = module.types.at(tname);
        std::vector<std::string> mnames;
        for (const auto& [mname, _] : ctype.methods) {
            mnames.push_back(mname);
        }
        std::sort(mnames.begin(), mnames.end());
        for (const auto& mname : mnames) {
            out += disassemble_chunk(
                ctype.methods.at(mname).chunk,
                std::format("{}.{}", tname, mname)
            );
            out += "\n";
        }
    }

    return out;
}

} // namespace nox
