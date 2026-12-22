#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "nox/ast.hpp"
#include "nox/gc.hpp"
#include "nox/source.hpp"

namespace nox {

enum class OpCode : std::uint8_t {
    // Constants & stack manipulation
    Constant,        // u16 const_idx
    Void,
    True,
    False,
    Pop,
    Dup,

    // Local & Global variables
    GetLocal,        // u16 slot
    SetLocal,        // u16 slot
    DefineGlobal,    // u16 name_const_idx
    GetGlobal,       // u16 name_const_idx
    SetGlobal,       // u16 name_const_idx

    // Arithmetic & logic
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Negate,
    Not,
    Equal,
    NotEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,

    // Control flow
    Jump,            // u16 target_ip
    JumpIfFalse,     // u16 target_ip (peeks top; does not pop)
    JumpIfTrue,      // u16 target_ip (peeks top; does not pop)
    JumpIfFalsePop,  // u16 target_ip (pops top)

    // Functions, methods & built-ins
    Call,            // u16 name_const_idx, u8 argc (user fn or bound C++ host fn)
    CallMethod,      // u16 method_const_idx, u8 argc
    CallBuiltin,     // u8 builtin_id, u8 argc
    Return,

    // Structs & Classes
    Construct,       // u16 type_const_idx, u8 argc
    CloneIfStruct,   // Deep-copies top of stack if it is a value-type `struct`
    GetField,        // u16 field_const_idx
    SetField,        // u16 field_const_idx (stack: [obj, value] -> leaves value)
    CoerceFloat,     // Converts top int -> float if needed

    // Verse-style `<decides>` failure handling
    PushFailHandler, // u16 catch_ip
    PopFailHandler,
    FailIfFalse,     // Pops bool; if false, unwinds cleanly to active fail handler

    // Signals & Verse-style `<suspends>` structured concurrency
    Sleep,           // Pops seconds (number), suspends fiber for timer duration
    EmitSignal,      // u16 signal_const_idx, u8 argc (stack: [obj, arg0..argN-1] -> void)
    AwaitSignal,     // u16 signal_const_idx (stack: [obj] -> suspends until signal, pushes payload/void)
    Spawn,           // u16 fn_const_idx, u8 capture_argc (launches detached fiber -> void)
    JoinConcurrency, // u8 mode (0=Race, 1=Sync, 2=Rush), u8 branch_count, u8 capture_argc, u16 branch_fn_idxs...

    // Lists, Maps & Enums
    MakeList,        // u16 elem_count (pops count elements -> pushes ObjList)
    MakeMap,         // u16 entry_count (pops count*2 k,v pairs -> pushes ObjMap)
    GetIndex,        // (stack: [list, int_idx] -> elem)
    SetIndex,        // (stack: [list|map, key_or_idx, val] -> val)
    ListLen,         // (stack: [list|map] -> int_len)
    ListPush,        // (stack: [list, val] -> void)
    ListPop,         // (stack: [list] -> popped_elem)
    MapGet,          // (stack: [map, key] -> val, or triggers Verse `<decides>` failure if missing!)
    MapHas,          // (stack: [map, key] -> bool)
    MapRemove,       // (stack: [map, key] -> bool)
    MakeEnum,        // u16 enum_name_idx, u16 variant_name_idx, u16 tag -> ObjEnum

    // v0.3 Fast Compact Opcodes & Fused Superinstructions
    ConstNum,                     // u16 const_idx -> pushes pre-decoded VMValue number
    GetLocal0,                    // pushes local[0]
    GetLocal1,                    // pushes local[1]
    GetLocal2,                    // pushes local[2]
    GetLocal3,                    // pushes local[3]
    GetLocalByte,                 // u8 slot -> pushes local[slot]
    SetLocalByte,                 // u8 slot -> stores top into local[slot]
    SetLocalPopByte,              // u8 slot -> pops top into local[slot]
    IncLocalInt,                  // u8 slot -> local[slot] += 1
    AddLocalConstInt,             // u8 slot, u8 imm -> pushes local[slot] + imm
    SubLocalConstInt,             // u8 slot, u8 imm -> pushes local[slot] - imm
    GetSelfField,                 // u16 field_const_idx -> pushes local[0].field (inline cached)
    LessLocalConstJumpFalse,      // u8 slot, u16 const_idx, u16 target_ip
    LessEqualLocalConstJumpFalse, // u8 slot, u16 const_idx, u16 target_ip
    LessLocalLocalJumpFalse,      // u8 slot_a, u8 slot_b, u16 target_ip

    // Tier 1 Optionals (`T?`, `none`, `??`, `?.`) & `defer`
    None,                         // pushes `none` (kValNone)
    FailIfNone,                   // peeks top; if `none`, unwinds to active fail handler
    JumpIfNone,                   // u16 target_ip (peeks top; jumps if `none`)
    JumpIfNotNone,                // u16 target_ip (peeks top; jumps if not `none`)
    PushDefer,                    // u16 fn_const_idx, u8 capture_argc, u8 scope_depth
    RunDefers,                    // u8 min_scope_depth
    MakeClosure,                  // u16 fn_const_idx, u8 capture_argc
    CallValue,                    // u8 argc (stack: [closure, arg0..argN-1] -> result)
    ConnectSignal,                // u16 signal_const_idx (stack: [obj, closure] -> void)
    Branch,                       // u16 fn_const_idx, u8 capture_argc (scoped child fiber -> void)
    MakeEnumPayload,              // u16 ename_idx, u16 vname_idx, u16 tag, u8 argc
    GetEnumTag,                   // (stack: [enum] -> int tag)
    GetEnumField,                 // u8 field_idx (stack: [enum] -> payload[field_idx])
    MakeWeak,                     // (stack: [instance] -> ObjWeak)
    GetLocalField,                // u8 slot, u16 field_const_idx -> pushes bp[slot].field (inline cached)
    SetSelfField,                 // u16 field_const_idx (stack: [val] -> [val], sets bp[0].field inline cached)
    ListIterNext,                 // u8 list_slot, u8 idx_slot, u8 var_slot, u16 exit_ip
    FromJson,                     // u16 type_const_idx (stack: [json_str] -> T, or <decides> fail)
};

enum class BuiltinId : std::uint8_t {
    Print = 0,
    Str = 1,
    Int = 2,
    Float = 3,
    Len = 4,
    Abs = 5,
    Min = 6,
    Max = 7,
    Sqrt = 8,
    Sin = 9,
    Cos = 10,
    Tan = 11,
    Floor = 12,
    Ceil = 13,
    Round = 14,
    Pow = 15,
    Clamp = 16,
    Lerp = 17,
    ClockMs = 18,
    Asin = 19,
    Acos = 20,
    Atan2 = 21,
    Sign = 22,
    MoveToward = 23,
    Smoothstep = 24,
    DegToRad = 25,
    RadToDeg = 26,
    RandFloat = 27,
    RandInt = 28,
    ToJson = 29,
    SeedRand = 30,
    FormatVal = 31,
};

/// Pure compile-time constant stored inside a BytecodeChunk (decoupled from GC heap).
using ConstantValue = std::variant<std::int64_t, double, std::string>;

/// Lightweight monomorphic inline cache entry attached per bytecode offset at load time.
struct InlineCacheEntry {
    const void* key = nullptr; // TypeLayout* (for GetField / SetField / CallMethod)
    const void* ptr = nullptr; // CompiledFunction* / CompiledType* / HostCallback*
    std::uint32_t slot = 0;    // Field slot index or flag (1 = host function)
};

struct BytecodeChunk {
    std::vector<std::uint8_t> code;
    std::vector<SourceSpan> spans;
    std::vector<ConstantValue> constants;
    mutable std::vector<VMValue> fast_constants;
    mutable std::vector<InlineCacheEntry> ic;

    void emit_op(OpCode op, SourceSpan span);
    void emit_u8(std::uint8_t byte, SourceSpan span);
    void emit_u16(std::uint16_t value, SourceSpan span);
    std::uint16_t add_constant(ConstantValue value);

    std::size_t emit_jump(OpCode op, SourceSpan span);
    void patch_jump(std::size_t operand_offset, std::uint16_t target_ip);

    [[nodiscard]] std::uint16_t read_u16(std::size_t offset) const noexcept;
};

struct CompiledFunction {
    std::string name;
    std::vector<std::string> param_names;
    std::vector<std::string> param_types;
    std::vector<std::string> local_names;
    std::vector<bool> param_is_float;
    std::uint64_t float_param_mask = 0;
    std::vector<std::shared_ptr<CompiledFunction>> param_defaults;
    bool has_float_params = false;
    std::string return_type = "void";
    std::uint16_t local_count = 0;
    std::uint16_t capture_count = 0;
    std::uint16_t param_count = 0;
    std::int32_t getter_field_slot = -1; // >= 0 for trivial 1-field getter methods (`return self.field`)
    bool getter_coerces_float = false;
    bool is_method = false;
    bool decides = false;
    bool suspends = false;
    bool transacts = false;
    BytecodeChunk chunk;
};

struct CompiledField {
    std::string name;
    std::string type_name;
    bool is_mutable = true;
    std::vector<std::string> attributes;
    std::unordered_map<std::string, std::string> export_meta;
    std::optional<CompiledFunction> default_fn;
};

struct CompiledSignal {
    std::string name;
    std::vector<std::string> param_types;
};

struct CompiledType {
    TypeDeclKind kind = TypeDeclKind::Struct;
    std::string name;
    std::vector<CompiledField> fields;
    std::vector<CompiledSignal> signals;
    std::unordered_map<std::string, CompiledFunction> methods;
    std::shared_ptr<TypeLayout> layout;
    bool has_float_fields = false;
};

/// Self-contained compiled bytecode artifact produced from a `.noxl` source file.
/// Cleanly separated from live VM state so modules can be hot-reloaded at runtime.
struct CompiledModule {
    std::string name;
    CompiledFunction top_level;
    std::unordered_map<std::string, CompiledFunction> functions;
    std::unordered_map<std::string, CompiledType> types;
};

[[nodiscard]] std::string_view opcode_name(OpCode op) noexcept;
[[nodiscard]] std::string disassemble_chunk(const BytecodeChunk& chunk, std::string_view label);
[[nodiscard]] std::string disassemble_module(const CompiledModule& module);

} // namespace nox
