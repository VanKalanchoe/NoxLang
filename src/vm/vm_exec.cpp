#include "nox/vm.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <utility>

namespace nox {

namespace {
constexpr std::size_t kMaxCallFrames = 512;
} // namespace

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#define NOX_USE_COMPUTED_GOTO 1
#else
#define NOX_USE_COMPUTED_GOTO 0
#endif

VM::StepOutcome VM::step_fiber(Fiber& fiber, std::size_t target_frame_depth) {
    if (instruction_limit_ == 0 && !debug_hook_ && !profiling_enabled_) [[likely]] {
        return step_fiber_impl<false>(fiber, target_frame_depth);
    }
    if (profiling_enabled_) [[unlikely]] {
        const auto t0 = std::chrono::steady_clock::now();
        auto out = step_fiber_impl<true>(fiber, target_frame_depth);
        const auto t1 = std::chrono::steady_clock::now();
        prof_total_ms_ += std::chrono::duration<double, std::milli>(t1 - t0).count();
        return out;
    }
    return step_fiber_impl<true>(fiber, target_frame_depth);
}

template <bool Checked>
VM::StepOutcome VM::step_fiber_impl(Fiber& fiber, std::size_t target_frame_depth) {
    if (fiber.frames.size() <= target_frame_depth) {
        return StepOutcome::Finished;
    }

    // Expand fiber stack to a generous contiguous workspace so hot ops use raw `VMValue* sp`
    // with zero vector capacity checks, syncing exact live size before GC / external calls / return.
    std::size_t initial_live = fiber.stack.size();
    if (fiber.stack.size() < initial_live + 512) {
        fiber.stack.resize(std::max<std::size_t>(initial_live + 512, 4096));
    }

    VMValue* stack_data = fiber.stack.data();
    VMValue* stack_end  = stack_data + fiber.stack.size();
    VMValue* sp         = stack_data + initial_live;
    VMValue* bp         = nullptr;

    CallFrame* frame              = nullptr;
    const BytecodeChunk* chunk    = nullptr;
    const std::uint8_t* code      = nullptr;
    const std::uint8_t* pc        = nullptr;
    const VMValue* fconsts        = nullptr;
    InlineCacheEntry* ic          = nullptr;

    struct ProfFrame {
        const CompiledFunction* fn = nullptr;
        std::chrono::steady_clock::time_point start{};
        double child_ms = 0.0;
    };
    std::vector<ProfFrame> prof_stack;

    auto sync_profiler_frames = [&](std::size_t desired_depth) {
        if (!profiling_enabled_) return;
        const std::size_t rel_desired = (desired_depth > target_frame_depth) ? (desired_depth - target_frame_depth) : 0;
        const auto now = std::chrono::steady_clock::now();
        while (prof_stack.size() > rel_desired) {
            ProfFrame top = prof_stack.back();
            prof_stack.pop_back();
            const double elapsed = std::chrono::duration<double, std::milli>(now - top.start).count();
            const double self_ms = std::max(0.0, elapsed - top.child_ms);
            if (top.fn) {
                auto& st = prof_functions_[top.fn->name];
                if (st.name.empty()) st.name = top.fn->name;
                st.inclusive_ms += elapsed;
                st.self_ms += self_ms;
            }
            if (!prof_stack.empty()) {
                prof_stack.back().child_ms += elapsed;
            }
        }
        while (prof_stack.size() < rel_desired && (target_frame_depth + prof_stack.size()) < fiber.frames.size()) {
            const CompiledFunction* fn = fiber.frames[target_frame_depth + prof_stack.size()].function;
            if (fn) {
                auto& st = prof_functions_[fn->name];
                if (st.name.empty()) st.name = fn->name;
                ++st.calls;
            }
            prof_stack.push_back(ProfFrame{fn, now, 0.0});
        }
    };

    struct ProfFlushGuard {
        decltype(sync_profiler_frames)& flush;
        ~ProfFlushGuard() {
            if constexpr (Checked) {
                flush(0);
            }
        }
    } prof_flush_guard{sync_profiler_frames};
    (void)prof_flush_guard;

    auto load_frame = [&]() {
        if constexpr (Checked) {
            sync_profiler_frames(fiber.frames.size());
        }
        frame   = &fiber.frames.back();
        chunk   = &frame->function->chunk;
        code    = chunk->code.data();
        pc      = code + frame->ip;
        fconsts = chunk->fast_constants.data();
        ic      = chunk->ic.data();
        bp      = stack_data + frame->stack_base;
    };

    auto grow_stack = [&](std::size_t need) {
        const std::size_t live = static_cast<std::size_t>(sp - stack_data);
        const std::size_t new_sz = std::max<std::size_t>(fiber.stack.size() * 2, live + need + 512);
        fiber.stack.resize(new_sz);
        stack_data = fiber.stack.data();
        stack_end  = stack_data + fiber.stack.size();
        sp         = stack_data + live;
        bp         = stack_data + frame->stack_base;
    };

    auto sync_live_stack = [&]() noexcept {
        fiber.stack.resize(static_cast<std::size_t>(sp - stack_data));
    };

    auto restore_workspace = [&]() {
        const std::size_t live = fiber.stack.size();
        if (fiber.stack.size() < live + 256) {
            fiber.stack.resize(live + 512);
        }
        stack_data = fiber.stack.data();
        stack_end  = stack_data + fiber.stack.size();
        sp         = stack_data + live;
        if (!fiber.frames.empty()) {
            load_frame();
        }
    };

    auto read_u16 = [&]() noexcept -> std::uint16_t {
        const std::uint16_t v = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(pc[0]) << 8) | static_cast<std::uint16_t>(pc[1])
        );
        pc += 2;
        return v;
    };

    auto read_string_const = [&]() -> const std::string& {
        return std::get<std::string>(chunk->constants[read_u16()]);
    };

    std::size_t op_ip = 0;
    auto cur_span = [&]() -> SourceSpan {
        return op_ip < chunk->spans.size() ? chunk->spans[op_ip] : SourceSpan{};
    };

    auto maybe_gc = [&]() {
        if (heap_.should_collect()) [[unlikely]] {
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            (void)collect_garbage();
            restore_workspace();
        }
    };

    auto fail_err = [&](std::string msg, std::string hint = {}) {
        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();
        report_error(cur_span(), std::move(msg), std::move(hint));
    };

    std::size_t last_debug_line = 0;
    std::size_t last_debug_depth = 0;
    auto check_debug_hook = [&]() {
        if (!active_source_) return;
        const SourceSpan spn = cur_span();
        if (spn.start == 0 && spn.length == 0) return;
        const auto loc = active_source_->locate(spn.start);
        const std::size_t depth = fiber.frames.size();
        if (loc.line == last_debug_line && depth == last_debug_depth) return;
        last_debug_line = loc.line;
        last_debug_depth = depth;

        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();

        DebugState st;
        st.line = loc.line;
        st.column = loc.column;
        st.frame_depth = depth;
        st.frames.reserve(fiber.frames.size());
        for (std::size_t fi = fiber.frames.size(); fi-- > 0;) {
            const CallFrame& cf = fiber.frames[fi];
            DebugFrameInfo dfi;
            dfi.function_name = cf.function ? cf.function->name : "<unknown>";
            if (cf.function && cf.ip < cf.function->chunk.spans.size()) {
                const auto floc = active_source_->locate(cf.function->chunk.spans[cf.ip].start);
                dfi.line = floc.line;
                dfi.column = floc.column;
            } else {
                dfi.line = loc.line;
                dfi.column = loc.column;
            }
            if (cf.function) {
                const std::size_t nlocals = cf.function->local_names.size();
                for (std::size_t li = 0; li < nlocals; ++li) {
                    if (cf.function->local_names[li].empty()) continue;
                    const std::size_t sidx = cf.stack_base + li;
                    if (sidx >= fiber.stack.size()) break;
                    const VMValue& lv = fiber.stack[sidx];
                    if (lv.is_void()) continue;
                    dfi.locals.push_back(DebugVariable{
                        .name = cf.function->local_names[li],
                        .value = lv.to_string(),
                        .type = std::string(lv.type_name()),
                        .raw = lv,
                    });
                }
            }
            st.frames.push_back(std::move(dfi));
        }
        st.globals.reserve(globals_.size());
        for (const auto& [gname, gval] : globals_) {
            if (gval.is_void()) continue;
            st.globals.push_back(DebugVariable{
                .name = gname,
                .value = gval.to_string(),
                .type = std::string(gval.type_name()),
                .raw = gval,
            });
        }
        std::sort(st.globals.begin(), st.globals.end(), [](const DebugVariable& a, const DebugVariable& b) {
            return a.name < b.name;
        });

        const bool keep_going = debug_hook_(st);
        restore_workspace();
        if (!keep_going) {
            fail_err("debug session terminated");
        }
    };

    auto dispatch_user_op = [&](const char* op_name, std::size_t arg_count) -> bool {
        VMValue* new_bp = sp - arg_count - 1;
        const VMValue recv = new_bp[0];
        if (!recv.is_obj()) return false;
        const ObjHeader* obj = recv.as_obj();
        if (obj->kind != ObjKind::Struct && obj->kind != ObjKind::Instance) return false;
        const TypeLayout* lay = static_cast<const SlottedObject*>(obj)->layout;
        const auto* ctype = static_cast<const CompiledType*>(lay->compiled_type);
        if (!ctype) {
            auto tit = module_.types.find(lay->type_name);
            if (tit != module_.types.end()) ctype = &tit->second;
        }
        if (!ctype) return false;
        auto mit = ctype->methods.find(op_name);
        if (mit == ctype->methods.end()) return false;
        const CompiledFunction* method = &mit->second;
        if (fiber.frames.size() >= kMaxCallFrames) [[unlikely]] {
            fail_err(std::format("maximum recursion depth ({}) exceeded", kMaxCallFrames));
        }
        if (sp + method->local_count + 64 > stack_end) [[unlikely]] {
            grow_stack(method->local_count + 64);
            new_bp = sp - arg_count - 1;
        }
        if (method->has_float_params && arg_count == 1 && method->param_is_float[0] && new_bp[1].is_int()) {
            new_bp[1] = VMValue{new_bp[1].as_double()};
        }
        const std::size_t total_passed = arg_count + 1;
        if (method->local_count > total_passed) {
            for (std::size_t i = total_passed; i < method->local_count; ++i) {
                new_bp[i] = VMValue{};
            }
            sp = new_bp + method->local_count;
        }
        frame->ip = static_cast<std::size_t>(pc - code);
        fiber.frames.push_back(CallFrame{
            .function = method,
            .ip = 0,
            .stack_base = static_cast<std::size_t>(new_bp - stack_data),
        });
        load_frame();
        return true;
    };

    load_frame();

#if NOX_USE_COMPUTED_GOTO
    static constexpr void* kDispatchTable[] = {
        &&OP_Constant,
        &&OP_Void,
        &&OP_True,
        &&OP_False,
        &&OP_Pop,
        &&OP_Dup,
        &&OP_GetLocal,
        &&OP_SetLocal,
        &&OP_DefineGlobal,
        &&OP_GetGlobal,
        &&OP_SetGlobal,
        &&OP_Add,
        &&OP_Sub,
        &&OP_Mul,
        &&OP_Div,
        &&OP_Mod,
        &&OP_Negate,
        &&OP_Not,
        &&OP_Equal,
        &&OP_NotEqual,
        &&OP_Less,
        &&OP_LessEqual,
        &&OP_Greater,
        &&OP_GreaterEqual,
        &&OP_Jump,
        &&OP_JumpIfFalse,
        &&OP_JumpIfTrue,
        &&OP_JumpIfFalsePop,
        &&OP_Call,
        &&OP_CallMethod,
        &&OP_CallBuiltin,
        &&OP_Return,
        &&OP_Construct,
        &&OP_CloneIfStruct,
        &&OP_GetField,
        &&OP_SetField,
        &&OP_CoerceFloat,
        &&OP_PushFailHandler,
        &&OP_PopFailHandler,
        &&OP_FailIfFalse,
        &&OP_Sleep,
        &&OP_EmitSignal,
        &&OP_AwaitSignal,
        &&OP_Spawn,
        &&OP_JoinConcurrency,
        &&OP_MakeList,
        &&OP_MakeMap,
        &&OP_GetIndex,
        &&OP_SetIndex,
        &&OP_ListLen,
        &&OP_ListPush,
        &&OP_ListPop,
        &&OP_MapGet,
        &&OP_MapHas,
        &&OP_MapRemove,
        &&OP_MakeEnum,
        &&OP_ConstNum,
        &&OP_GetLocal0,
        &&OP_GetLocal1,
        &&OP_GetLocal2,
        &&OP_GetLocal3,
        &&OP_GetLocalByte,
        &&OP_SetLocalByte,
        &&OP_SetLocalPopByte,
        &&OP_IncLocalInt,
        &&OP_AddLocalConstInt,
        &&OP_SubLocalConstInt,
        &&OP_GetSelfField,
        &&OP_LessLocalConstJumpFalse,
        &&OP_LessEqualLocalConstJumpFalse,
        &&OP_LessLocalLocalJumpFalse,
        &&OP_None,
        &&OP_FailIfNone,
        &&OP_JumpIfNone,
        &&OP_JumpIfNotNone,
        &&OP_PushDefer,
        &&OP_RunDefers,
        &&OP_MakeClosure,
        &&OP_CallValue,
        &&OP_ConnectSignal,
        &&OP_Branch,
        &&OP_MakeEnumPayload,
        &&OP_GetEnumTag,
        &&OP_GetEnumField,
        &&OP_MakeWeak,
        &&OP_GetLocalField,
        &&OP_SetSelfField,
        &&OP_ListIterNext,
        &&OP_FromJson,
    };
    static_assert(
        sizeof(kDispatchTable) / sizeof(kDispatchTable[0]) ==
            static_cast<std::size_t>(OpCode::FromJson) + 1,
        "Computed-goto dispatch table out of sync with OpCode enum"
    );

#define NOX_DISPATCH()                                                                \
    do {                                                                              \
        if constexpr (Checked) {                                                      \
            ++instructions_executed_;                                                 \
            if (instruction_limit_ > 0 && instructions_executed_ > instruction_limit_) [[unlikely]] { \
                op_ip = static_cast<std::size_t>(pc - code);                          \
                fail_err(                                                             \
                    std::format("instruction budget ({}) exceeded", instruction_limit_), \
                    "check for an infinite loop in your script"                       \
                );                                                                    \
            }                                                                         \
            op_ip = static_cast<std::size_t>(pc - code);                              \
            if (debug_hook_) [[unlikely]] { check_debug_hook(); }                     \
        } else {                                                                      \
            op_ip = static_cast<std::size_t>(pc - code);                              \
        }                                                                             \
        goto *kDispatchTable[*pc++];                                                  \
    } while (0)

#define NOX_OP(name) OP_##name:

    NOX_DISPATCH();
#else
    for (;;) {
    vm_dispatch_next:
        if constexpr (Checked) {
            ++instructions_executed_;
            if (instruction_limit_ > 0 && instructions_executed_ > instruction_limit_) [[unlikely]] {
                op_ip = static_cast<std::size_t>(pc - code);
                fail_err(
                    std::format("instruction budget ({}) exceeded", instruction_limit_),
                    "check for an infinite loop in your script"
                );
            }
            op_ip = static_cast<std::size_t>(pc - code);
            if (debug_hook_) [[unlikely]] { check_debug_hook(); }
        } else {
            op_ip = static_cast<std::size_t>(pc - code);
        }
        switch (static_cast<OpCode>(*pc++)) {
#define NOX_DISPATCH() goto vm_dispatch_next
#define NOX_OP(name) case OpCode::name:
#endif

    // =========================================================================
    // HOTTEST FAST OPCODES & FUSED SUPERINSTRUCTIONS
    // =========================================================================
    NOX_OP(ConstNum) {
        *sp++ = fconsts[read_u16()];
        NOX_DISPATCH();
    }
    NOX_OP(GetLocal0) { *sp++ = bp[0]; NOX_DISPATCH(); }
    NOX_OP(GetLocal1) { *sp++ = bp[1]; NOX_DISPATCH(); }
    NOX_OP(GetLocal2) { *sp++ = bp[2]; NOX_DISPATCH(); }
    NOX_OP(GetLocal3) { *sp++ = bp[3]; NOX_DISPATCH(); }
    NOX_OP(GetLocalByte) { *sp++ = bp[*pc++]; NOX_DISPATCH(); }
    NOX_OP(SetLocalByte) { bp[*pc++] = sp[-1]; NOX_DISPATCH(); }
    NOX_OP(SetLocalPopByte) { bp[*pc++] = *--sp; NOX_DISPATCH(); }

    NOX_OP(IncLocalInt) {
        VMValue& slot = bp[*pc++];
        if (slot.is_int()) [[likely]] {
            slot = VMValue{slot.as_int() + 1};
        } else {
            slot = VMValue{slot.as_double() + 1.0};
        }
        NOX_DISPATCH();
    }
    NOX_OP(AddLocalConstInt) {
        const VMValue v = bp[*pc++];
        const std::int64_t imm = *pc++;
        if (v.is_int()) [[likely]] {
            *sp++ = VMValue{v.as_int() + imm};
        } else {
            *sp++ = VMValue{v.as_double() + static_cast<double>(imm)};
        }
        NOX_DISPATCH();
    }
    NOX_OP(SubLocalConstInt) {
        const VMValue v = bp[*pc++];
        const std::int64_t imm = *pc++;
        if (v.is_int()) [[likely]] {
            *sp++ = VMValue{v.as_int() - imm};
        } else {
            *sp++ = VMValue{v.as_double() - static_cast<double>(imm)};
        }
        NOX_DISPATCH();
    }
    NOX_OP(GetSelfField) {
        const std::uint16_t name_idx = read_u16();
        const auto* sobj = static_cast<const SlottedObject*>(bp[0].as_obj());
        const TypeLayout* lay = sobj->layout;
        InlineCacheEntry& entry = ic[op_ip];
        if (entry.key == lay) [[likely]] {
            *sp++ = sobj->slot(entry.slot);
        } else {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            auto idx = lay->find_slot(fname);
            if (!idx) fail_err(std::format("`{}` has no field `{}`", lay->type_name, fname));
            entry.key = lay;
            entry.slot = *idx;
            *sp++ = sobj->slot(*idx);
        }
        NOX_DISPATCH();
    }
    NOX_OP(LessLocalConstJumpFalse) {
        const VMValue lhs = bp[*pc++];
        const VMValue rhs = fconsts[read_u16()];
        const std::uint16_t target = read_u16();
        const bool ok = (lhs.is_int() && rhs.is_int())
            ? (lhs.as_int() < rhs.as_int())
            : (lhs.as_double() < rhs.as_double());
        if (!ok) pc = code + target;
        NOX_DISPATCH();
    }
    NOX_OP(LessEqualLocalConstJumpFalse) {
        const VMValue lhs = bp[*pc++];
        const VMValue rhs = fconsts[read_u16()];
        const std::uint16_t target = read_u16();
        const bool ok = (lhs.is_int() && rhs.is_int())
            ? (lhs.as_int() <= rhs.as_int())
            : (lhs.as_double() <= rhs.as_double());
        if (!ok) pc = code + target;
        NOX_DISPATCH();
    }
    NOX_OP(LessLocalLocalJumpFalse) {
        const VMValue lhs = bp[*pc++];
        const VMValue rhs = bp[*pc++];
        const std::uint16_t target = read_u16();
        const bool ok = (lhs.is_int() && rhs.is_int())
            ? (lhs.as_int() < rhs.as_int())
            : (lhs.as_double() < rhs.as_double());
        if (!ok) pc = code + target;
        NOX_DISPATCH();
    }

    // =========================================================================
    // CONSTANTS, STACK, LOCALS & GLOBALS
    // =========================================================================
    NOX_OP(Constant) {
        const std::uint16_t idx = read_u16();
        const ConstantValue& c = chunk->constants[idx];
        if (c.index() < 2) {
            *sp++ = fconsts[idx];
        } else {
            auto* str = heap_.alloc_string(*std::get_if<std::string>(&c));
            *sp++ = VMValue{static_cast<ObjHeader*>(str)};
            maybe_gc();
        }
        NOX_DISPATCH();
    }
    NOX_OP(Void)  { *sp++ = VMValue{}; NOX_DISPATCH(); }
    NOX_OP(None)  { *sp++ = VMValue::make_none(); NOX_DISPATCH(); }
    NOX_OP(True)  { *sp++ = VMValue{true}; NOX_DISPATCH(); }
    NOX_OP(False) { *sp++ = VMValue{false}; NOX_DISPATCH(); }
    NOX_OP(Pop)   { --sp; NOX_DISPATCH(); }
    NOX_OP(Dup)   { *sp = sp[-1]; ++sp; NOX_DISPATCH(); }

    NOX_OP(GetLocal) {
        *sp++ = bp[read_u16()];
        NOX_DISPATCH();
    }
    NOX_OP(SetLocal) {
        bp[read_u16()] = sp[-1];
        NOX_DISPATCH();
    }
    NOX_OP(DefineGlobal) {
        const std::string& name = read_string_const();
        globals_[name] = *--sp;
        NOX_DISPATCH();
    }
    NOX_OP(GetGlobal) {
        const std::string& name = read_string_const();
        auto it = globals_.find(name);
        if (it == globals_.end()) fail_err(std::format("undefined variable `{}`", name));
        *sp++ = it->second;
        NOX_DISPATCH();
    }
    NOX_OP(SetGlobal) {
        const std::string& name = read_string_const();
        auto it = globals_.find(name);
        if (it == globals_.end()) fail_err(std::format("cannot assign to undefined variable `{}`", name));
        if (fiber.tx_depth > 0) [[unlikely]] {
            fiber.undo_log.push_back(UndoEntry{
                .kind = UndoKind::SetGlobal,
                .global_name = name,
                .old_val = it->second,
            });
        }
        if (it->second.is_float() && sp[-1].is_int()) {
            it->second = VMValue{sp[-1].as_double()};
        } else {
            it->second = sp[-1];
        }
        NOX_DISPATCH();
    }

    // =========================================================================
    // ARITHMETIC & LOGIC
    // =========================================================================
    NOX_OP(Add) {
        const VMValue rhs = sp[-1];
        const VMValue lhs = sp[-2];
        if (lhs.is_int() && rhs.is_int()) [[likely]] {
            --sp;
            sp[-1] = VMValue{lhs.as_int() + rhs.as_int()};
        } else if (lhs.is_float() && rhs.is_float()) {
            --sp;
            sp[-1] = VMValue{lhs.as_float_raw() + rhs.as_float_raw()};
        } else if (lhs.is_number() && rhs.is_number()) {
            --sp;
            sp[-1] = VMValue{lhs.as_double() + rhs.as_double()};
        } else if (lhs.is_string() && rhs.is_string()) {
            --sp;
            const auto* sa = static_cast<const ObjString*>(lhs.as_obj());
            const auto* sb = static_cast<const ObjString*>(rhs.as_obj());
            auto* joined = heap_.alloc_string(sa->value + sb->value);
            sp[-1] = VMValue{static_cast<ObjHeader*>(joined)};
            maybe_gc();
        } else if (dispatch_user_op("__op_add", 1)) {
            NOX_DISPATCH();
        } else {
            fail_err(std::format("cannot add `{}` and `{}`", lhs.type_name(), rhs.type_name()));
        }
        NOX_DISPATCH();
    }
    NOX_OP(Sub) {
        const VMValue rhs = sp[-1];
        const VMValue lhs = sp[-2];
        if (lhs.is_int() && rhs.is_int()) [[likely]] {
            --sp;
            sp[-1] = VMValue{lhs.as_int() - rhs.as_int()};
        } else if (lhs.is_number() && rhs.is_number()) {
            --sp;
            sp[-1] = VMValue{lhs.as_double() - rhs.as_double()};
        } else if (dispatch_user_op("__op_sub", 1)) {
            NOX_DISPATCH();
        } else {
            fail_err(std::format("cannot subtract `{}` and `{}`", lhs.type_name(), rhs.type_name()));
        }
        NOX_DISPATCH();
    }
    NOX_OP(Mul) {
        const VMValue rhs = sp[-1];
        const VMValue lhs = sp[-2];
        if (lhs.is_int() && rhs.is_int()) [[likely]] {
            --sp;
            sp[-1] = VMValue{lhs.as_int() * rhs.as_int()};
        } else if (lhs.is_number() && rhs.is_number()) {
            --sp;
            sp[-1] = VMValue{lhs.as_double() * rhs.as_double()};
        } else if (dispatch_user_op("__op_mul", 1)) {
            NOX_DISPATCH();
        } else {
            fail_err(std::format("cannot multiply `{}` and `{}`", lhs.type_name(), rhs.type_name()));
        }
        NOX_DISPATCH();
    }
    NOX_OP(Div) {
        const VMValue rhs = sp[-1];
        const VMValue lhs = sp[-2];
        if (lhs.is_int() && rhs.is_int()) {
            --sp;
            const auto d = rhs.as_int();
            if (d == 0) fail_err("division by zero");
            sp[-1] = VMValue{lhs.as_int() / d};
        } else if (lhs.is_number() && rhs.is_number()) {
            --sp;
            const double d = rhs.as_double();
            if (d == 0.0) fail_err("division by zero");
            sp[-1] = VMValue{lhs.as_double() / d};
        } else if (dispatch_user_op("__op_div", 1)) {
            NOX_DISPATCH();
        } else {
            fail_err(std::format("cannot divide `{}` and `{}`", lhs.type_name(), rhs.type_name()));
        }
        NOX_DISPATCH();
    }
    NOX_OP(Mod) {
        const VMValue rhs = *--sp;
        const VMValue lhs = sp[-1];
        if (lhs.is_int() && rhs.is_int()) {
            const auto d = rhs.as_int();
            if (d == 0) fail_err("modulo by zero");
            sp[-1] = VMValue{lhs.as_int() % d};
        } else {
            const double d = rhs.as_double();
            if (d == 0.0) fail_err("modulo by zero");
            sp[-1] = VMValue{std::fmod(lhs.as_double(), d)};
        }
        NOX_DISPATCH();
    }
    NOX_OP(Negate) {
        const VMValue v = sp[-1];
        if (v.is_int()) {
            sp[-1] = VMValue{-v.as_int()};
        } else if (v.is_float()) {
            sp[-1] = VMValue{-v.as_float_raw()};
        } else if (dispatch_user_op("__op_neg", 0)) {
            NOX_DISPATCH();
        } else {
            fail_err(std::format("cannot negate `{}`", v.type_name()));
        }
        NOX_DISPATCH();
    }
    NOX_OP(Not) {
        sp[-1] = VMValue{!sp[-1].as_bool()};
        NOX_DISPATCH();
    }
    NOX_OP(Equal) {
        const VMValue rhs = *--sp;
        sp[-1] = VMValue{vm_values_equal(sp[-1], rhs)};
        NOX_DISPATCH();
    }
    NOX_OP(NotEqual) {
        const VMValue rhs = *--sp;
        sp[-1] = VMValue{!vm_values_equal(sp[-1], rhs)};
        NOX_DISPATCH();
    }
    NOX_OP(Less) {
        const VMValue rhs = *--sp;
        const VMValue lhs = sp[-1];
        sp[-1] = (lhs.is_int() && rhs.is_int())
            ? VMValue{lhs.as_int() < rhs.as_int()}
            : VMValue{lhs.as_double() < rhs.as_double()};
        NOX_DISPATCH();
    }
    NOX_OP(LessEqual) {
        const VMValue rhs = *--sp;
        const VMValue lhs = sp[-1];
        sp[-1] = (lhs.is_int() && rhs.is_int())
            ? VMValue{lhs.as_int() <= rhs.as_int()}
            : VMValue{lhs.as_double() <= rhs.as_double()};
        NOX_DISPATCH();
    }
    NOX_OP(Greater) {
        const VMValue rhs = *--sp;
        const VMValue lhs = sp[-1];
        sp[-1] = (lhs.is_int() && rhs.is_int())
            ? VMValue{lhs.as_int() > rhs.as_int()}
            : VMValue{lhs.as_double() > rhs.as_double()};
        NOX_DISPATCH();
    }
    NOX_OP(GreaterEqual) {
        const VMValue rhs = *--sp;
        const VMValue lhs = sp[-1];
        sp[-1] = (lhs.is_int() && rhs.is_int())
            ? VMValue{lhs.as_int() >= rhs.as_int()}
            : VMValue{lhs.as_double() >= rhs.as_double()};
        NOX_DISPATCH();
    }

    // =========================================================================
    // CONTROL FLOW
    // =========================================================================
    NOX_OP(Jump) {
        pc = code + read_u16();
        NOX_DISPATCH();
    }
    NOX_OP(JumpIfFalse) {
        const std::uint16_t target = read_u16();
        if (!sp[-1].as_bool()) pc = code + target;
        NOX_DISPATCH();
    }
    NOX_OP(JumpIfTrue) {
        const std::uint16_t target = read_u16();
        if (sp[-1].as_bool()) pc = code + target;
        NOX_DISPATCH();
    }
    NOX_OP(JumpIfFalsePop) {
        const std::uint16_t target = read_u16();
        if (!(*--sp).as_bool()) pc = code + target;
        NOX_DISPATCH();
    }
    NOX_OP(JumpIfNone) {
        const std::uint16_t target = read_u16();
        if (sp[-1].is_none()) pc = code + target;
        NOX_DISPATCH();
    }
    NOX_OP(JumpIfNotNone) {
        const std::uint16_t target = read_u16();
        if (!sp[-1].is_none()) pc = code + target;
        NOX_DISPATCH();
    }

    // =========================================================================
    // CALLS, METHODS, BUILTINS & RETURN
    // =========================================================================
    NOX_OP(Call) {
        const std::uint16_t name_idx = read_u16();
        const std::uint8_t argc = *pc++;
        InlineCacheEntry& entry = ic[op_ip];

        // Ultra-fast inline-cached C++ Host Function Bridge (zero hash lookup, zero vector alloc!)
        if (entry.slot == 2) [[likely]] {
            const auto* host_fn = static_cast<const HostCallback*>(entry.ptr);
            if (argc <= 8) [[likely]] {
                VMValue fast_args[8];
                VMValue* arg_base = sp - argc;
                for (std::uint8_t i = 0; i < argc; ++i) fast_args[i] = arg_base[i];
                sp = arg_base;
                *sp++ = (*host_fn)(*this, std::span<const VMValue>(fast_args, argc));
                NOX_DISPATCH();
            }
            std::vector<VMValue> args(sp - argc, sp);
            sp -= argc;
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            VMValue res = (*host_fn)(*this, args);
            restore_workspace();
            *sp++ = res;
            maybe_gc();
            NOX_DISPATCH();
        }

        const CompiledFunction* callee = static_cast<const CompiledFunction*>(entry.ptr);
        if (!callee && entry.slot == 0) [[unlikely]] {
            const std::string& fn_name = std::get<std::string>(chunk->constants[name_idx]);
            if (auto it = module_.functions.find(fn_name); it != module_.functions.end()) {
                callee = &it->second;
                entry.ptr = callee;
            } else if (auto hit = host_functions_.find(fn_name); hit != host_functions_.end()) {
                entry.ptr = &hit->second;
                entry.slot = 2;
                if (argc <= 8) [[likely]] {
                    VMValue fast_args[8];
                    VMValue* arg_base = sp - argc;
                    for (std::uint8_t i = 0; i < argc; ++i) fast_args[i] = arg_base[i];
                    sp = arg_base;
                    *sp++ = hit->second(*this, std::span<const VMValue>(fast_args, argc));
                    NOX_DISPATCH();
                }
                std::vector<VMValue> args(sp - argc, sp);
                sp -= argc;
                frame->ip = static_cast<std::size_t>(pc - code);
                sync_live_stack();
                VMValue res = hit->second(*this, args);
                restore_workspace();
                *sp++ = res;
                maybe_gc();
                NOX_DISPATCH();
            } else {
                entry.slot = 1;
            }
        }

        if (callee) [[likely]] {
            if (fiber.frames.size() >= kMaxCallFrames) [[unlikely]] {
                fail_err(std::format("maximum recursion depth ({}) exceeded", kMaxCallFrames));
            }
            std::size_t passed_argc = argc;
            if (passed_argc < callee->param_count) [[unlikely]] {
                const std::size_t need_params = callee->param_names.size();
                frame->ip = static_cast<std::size_t>(pc - code);
                sync_live_stack();
                for (std::size_t i = passed_argc; i < need_params; ++i) {
                    VMValue def_val{};
                    if (i < callee->param_defaults.size() && callee->param_defaults[i]) {
                        const CompiledFunction* def_fn = callee->param_defaults[i].get();
                        const std::size_t target_depth = fiber.frames.size();
                        const std::size_t base = fiber.stack.size();
                        if (def_fn->local_count > 0) {
                            fiber.stack.resize(base + def_fn->local_count, VMValue{});
                        }
                        fiber.frames.push_back(CallFrame{
                            .function = def_fn,
                            .ip = 0,
                            .stack_base = base,
                        });
                        (void)step_fiber(fiber, target_depth);
                        def_val = fiber.result;
                    }
                    fiber.stack.push_back(def_val);
                }
                restore_workspace();
                passed_argc = need_params;
            }
            if (sp + callee->local_count + 64 > stack_end) [[unlikely]] {
                grow_stack(callee->local_count + 64);
            }
            VMValue* new_bp = sp - passed_argc;
            if (callee->has_float_params) {
                const std::uint64_t mask = callee->float_param_mask;
                for (std::size_t i = 0; i < passed_argc; ++i) {
                    if (((mask >> i) & 1ULL) && new_bp[i].is_int()) [[unlikely]] {
                        new_bp[i] = VMValue{new_bp[i].as_double()};
                    }
                }
            }
            if (callee->local_count > passed_argc) {
                for (std::size_t i = passed_argc; i < callee->local_count; ++i) {
                    new_bp[i] = VMValue{};
                }
                sp = new_bp + callee->local_count;
            }
            frame->ip = static_cast<std::size_t>(pc - code);
            const bool tx = callee->transacts;
            if (tx) [[unlikely]] ++fiber.tx_depth;
            fiber.frames.push_back(CallFrame{
                .function = callee,
                .ip = 0,
                .stack_base = static_cast<std::size_t>(new_bp - stack_data),
                .is_transact = tx,
            });
            load_frame();
            NOX_DISPATCH();
        }

        // Engine-agnostic C++ Host Function Bridge (or global closure variable)
        const std::string& fn_name = std::get<std::string>(chunk->constants[name_idx]);
        auto hit = host_functions_.find(fn_name);
        if (hit == host_functions_.end()) {
            if (auto git = globals_.find(fn_name); git != globals_.end() && git->second.is_closure()) {
                const auto* closure = static_cast<const ObjClosure*>(git->second.as_obj());
                const CompiledFunction* cl_fn = closure->fn;
                if (!cl_fn) {
                    if (auto fit = module_.functions.find(closure->fn_name); fit != module_.functions.end()) {
                        cl_fn = &fit->second;
                    }
                }
                if (!cl_fn) fail_err(std::format("missing closure target `{}`", closure->fn_name));
                if (fiber.frames.size() >= kMaxCallFrames) [[unlikely]] {
                    fail_err(std::format("maximum recursion depth ({}) exceeded", kMaxCallFrames));
                }
                const std::size_t cap_n = closure->captures.size();
                if (sp + cap_n + cl_fn->local_count + 64 > stack_end) [[unlikely]] {
                    grow_stack(cap_n + cl_fn->local_count + 64);
                }
                VMValue* new_bp = sp - argc;
                if (cap_n > 0) {
                    for (std::size_t i = argc; i-- > 0;) {
                        new_bp[cap_n + i] = new_bp[i];
                    }
                    for (std::size_t i = 0; i < cap_n; ++i) {
                        new_bp[i] = closure->captures[i];
                    }
                }
                const std::size_t total_passed = cap_n + argc;
                if (cl_fn->has_float_params) {
                    for (std::size_t i = cap_n; i < total_passed && i < cl_fn->param_is_float.size(); ++i) {
                        if (cl_fn->param_is_float[i] && new_bp[i].is_int()) {
                            new_bp[i] = VMValue{new_bp[i].as_double()};
                        }
                    }
                }
                if (cl_fn->local_count > total_passed) {
                    for (std::size_t i = total_passed; i < cl_fn->local_count; ++i) {
                        new_bp[i] = VMValue{};
                    }
                }
                sp = new_bp + std::max<std::size_t>(cl_fn->local_count, total_passed);
                frame->ip = static_cast<std::size_t>(pc - code);
                fiber.frames.push_back(CallFrame{
                    .function = cl_fn,
                    .ip = 0,
                    .stack_base = static_cast<std::size_t>(new_bp - stack_data),
                });
                load_frame();
                NOX_DISPATCH();
            }
            fail_err(std::format("undefined function `{}`", fn_name));
        }
        std::vector<VMValue> args(sp - argc, sp);
        sp -= argc;
        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();
        VMValue res = hit->second(*this, args);
        restore_workspace();
        *sp++ = res;
        maybe_gc();
        NOX_DISPATCH();
    }

    NOX_OP(CallMethod) {
        const std::uint16_t name_idx = read_u16();
        const std::uint8_t argc = *pc++;
        VMValue* new_bp = sp - argc - 1;
        const VMValue receiver = new_bp[0];

        if (!receiver.is_obj()) [[unlikely]] {
            const std::string& method_name = std::get<std::string>(chunk->constants[name_idx]);
            fail_err(std::format("type `{}` has no method `{}`", receiver.type_name(), method_name));
        }
        const ObjHeader* obj = receiver.as_obj();
        if (obj->kind == ObjKind::HostObject) [[unlikely]] {
            const std::string& method_name = std::get<std::string>(chunk->constants[name_idx]);
            auto* hobj = static_cast<ObjHostObject*>(receiver.as_obj());
            auto htit = host_types_.find(hobj->type_name);
            if (htit == host_types_.end()) {
                fail_err(std::format("unknown host type `{}`", hobj->type_name));
            }
            auto hmit = htit->second.methods.find(method_name);
            if (hmit == htit->second.methods.end()) {
                fail_err(std::format("host type `{}` has no method `{}`", hobj->type_name, method_name));
            }
            std::vector<VMValue> args(sp - argc, sp);
            sp = new_bp;
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            VMValue res = hmit->second.callback(*this, *hobj, args);
            restore_workspace();
            *sp++ = res;
            maybe_gc();
            NOX_DISPATCH();
        }
        if (obj->kind != ObjKind::Struct && obj->kind != ObjKind::Instance) [[unlikely]] {
            const std::string& method_name = std::get<std::string>(chunk->constants[name_idx]);
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            VMValue res = call_builtin_method(fiber, receiver, method_name, argc, cur_span());
            restore_workspace();
            *sp++ = res;
            maybe_gc();
            NOX_DISPATCH();
        }
        const TypeLayout* lay = static_cast<const SlottedObject*>(obj)->layout;
        InlineCacheEntry& entry = ic[op_ip];

        const CompiledFunction* method = nullptr;
        if (entry.key == lay && entry.ptr) [[likely]] {
            method = static_cast<const CompiledFunction*>(entry.ptr);
        } else {
            const std::string& method_name = std::get<std::string>(chunk->constants[name_idx]);
            const auto* ctype = static_cast<const CompiledType*>(lay->compiled_type);
            if (!ctype) {
                auto tit = module_.types.find(lay->type_name);
                if (tit != module_.types.end()) ctype = &tit->second;
            }
            if (!ctype) fail_err(std::format("type `{}` has no method `{}`", lay->type_name, method_name));
            auto mit = ctype->methods.find(method_name);
            if (mit == ctype->methods.end()) {
                fail_err(std::format("type `{}` has no method `{}`", lay->type_name, method_name));
            }
            method = &mit->second;
            entry.key = lay;
            entry.ptr = method;
        }

        if (method->getter_field_slot >= 0 && argc == 0) [[likely]] {
            VMValue val = static_cast<const SlottedObject*>(obj)->slot(static_cast<std::size_t>(method->getter_field_slot));
            if (method->getter_coerces_float && val.is_int()) [[unlikely]] {
                val = VMValue{val.as_double()};
            }
            new_bp[0] = val;
            sp = new_bp + 1;
            NOX_DISPATCH();
        }

        if (fiber.frames.size() >= kMaxCallFrames) [[unlikely]] {
            fail_err(std::format("maximum recursion depth ({}) exceeded", kMaxCallFrames));
        }
        std::size_t passed_argc = argc;
        if (passed_argc < method->param_count) [[unlikely]] {
            const std::size_t need_params = method->param_names.size();
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            for (std::size_t i = passed_argc; i < need_params; ++i) {
                VMValue def_val{};
                if (i < method->param_defaults.size() && method->param_defaults[i]) {
                    const CompiledFunction* def_fn = method->param_defaults[i].get();
                    const std::size_t target_depth = fiber.frames.size();
                    const std::size_t base = fiber.stack.size();
                    if (def_fn->local_count > 0) {
                        fiber.stack.resize(base + def_fn->local_count, VMValue{});
                    }
                    fiber.frames.push_back(CallFrame{
                        .function = def_fn,
                        .ip = 0,
                        .stack_base = base,
                    });
                    (void)step_fiber(fiber, target_depth);
                    def_val = fiber.result;
                }
                fiber.stack.push_back(def_val);
            }
            restore_workspace();
            passed_argc = need_params;
            new_bp = sp - passed_argc - 1;
        }
        if (sp + method->local_count + 64 > stack_end) [[unlikely]] {
            grow_stack(method->local_count + 64);
            new_bp = sp - passed_argc - 1;
        }
        if (method->has_float_params) {
            const std::uint64_t mask = method->float_param_mask;
            for (std::size_t i = 0; i < passed_argc; ++i) {
                if (((mask >> i) & 1ULL) && new_bp[1 + i].is_int()) [[unlikely]] {
                    new_bp[1 + i] = VMValue{new_bp[1 + i].as_double()};
                }
            }
        }
        const std::size_t total_passed = passed_argc + 1;
        if (method->local_count > total_passed) {
            for (std::size_t i = total_passed; i < method->local_count; ++i) {
                new_bp[i] = VMValue{};
            }
            sp = new_bp + method->local_count;
        }
        frame->ip = static_cast<std::size_t>(pc - code);
        const bool tx = method->transacts;
        if (tx) [[unlikely]] ++fiber.tx_depth;
        fiber.frames.push_back(CallFrame{
            .function = method,
            .ip = 0,
            .stack_base = static_cast<std::size_t>(new_bp - stack_data),
            .is_transact = tx,
        });
        load_frame();
        NOX_DISPATCH();
    }

    NOX_OP(CallBuiltin) {
        const auto bid = static_cast<BuiltinId>(*pc++);
        const std::uint8_t argc = *pc++;
        // Inline zero-overhead fast path for pure math & timer built-ins!
        switch (bid) {
            case BuiltinId::Sqrt:
                sp[-1] = VMValue{std::sqrt(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Floor:
                sp[-1] = VMValue{std::floor(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Ceil:
                sp[-1] = VMValue{std::ceil(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Round:
                sp[-1] = VMValue{std::round(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Sin:
                sp[-1] = VMValue{std::sin(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Cos:
                sp[-1] = VMValue{std::cos(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Tan:
                sp[-1] = VMValue{std::tan(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Pow:
                sp[-2] = VMValue{std::pow(sp[-2].as_double(), sp[-1].as_double())};
                --sp;
                NOX_DISPATCH();
            case BuiltinId::Clamp:
                if (sp[-3].is_int() && sp[-2].is_int() && sp[-1].is_int()) {
                    sp[-3] = VMValue{std::clamp(sp[-3].as_int(), sp[-2].as_int(), sp[-1].as_int())};
                } else {
                    sp[-3] = VMValue{std::clamp(sp[-3].as_double(), sp[-2].as_double(), sp[-1].as_double())};
                }
                sp -= 2;
                NOX_DISPATCH();
            case BuiltinId::Lerp: {
                const double a = sp[-3].as_double();
                const double b = sp[-2].as_double();
                const double t = sp[-1].as_double();
                sp[-3] = VMValue{a + (b - a) * t};
                sp -= 2;
                NOX_DISPATCH();
            }
            case BuiltinId::ClockMs: {
                const auto now = std::chrono::steady_clock::now().time_since_epoch();
                *sp++ = VMValue{std::chrono::duration<double, std::milli>(now).count()};
                NOX_DISPATCH();
            }
            case BuiltinId::Asin:
                sp[-1] = VMValue{std::asin(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Acos:
                sp[-1] = VMValue{std::acos(sp[-1].as_double())};
                NOX_DISPATCH();
            case BuiltinId::Atan2:
                sp[-2] = VMValue{std::atan2(sp[-2].as_double(), sp[-1].as_double())};
                --sp;
                NOX_DISPATCH();
            case BuiltinId::Sign:
                if (sp[-1].is_int()) {
                    const auto v = sp[-1].as_int();
                    sp[-1] = VMValue{static_cast<std::int64_t>(v > 0 ? 1 : (v < 0 ? -1 : 0))};
                } else {
                    const double v = sp[-1].as_double();
                    sp[-1] = VMValue{v > 0.0 ? 1.0 : (v < 0.0 ? -1.0 : 0.0)};
                }
                NOX_DISPATCH();
            case BuiltinId::MoveToward: {
                const double cur = sp[-3].as_double();
                const double target = sp[-2].as_double();
                const double max_delta = sp[-1].as_double();
                const double diff = target - cur;
                sp[-3] = (std::abs(diff) <= max_delta)
                    ? VMValue{target}
                    : VMValue{cur + (diff > 0.0 ? max_delta : -max_delta)};
                sp -= 2;
                NOX_DISPATCH();
            }
            case BuiltinId::Smoothstep: {
                const double e0 = sp[-3].as_double();
                const double e1 = sp[-2].as_double();
                const double x = sp[-1].as_double();
                if (e1 == e0) {
                    sp[-3] = VMValue{x < e0 ? 0.0 : 1.0};
                } else {
                    const double t = std::clamp((x - e0) / (e1 - e0), 0.0, 1.0);
                    sp[-3] = VMValue{t * t * (3.0 - 2.0 * t)};
                }
                sp -= 2;
                NOX_DISPATCH();
            }
            case BuiltinId::DegToRad:
                sp[-1] = VMValue{sp[-1].as_double() * (3.14159265358979323846 / 180.0)};
                NOX_DISPATCH();
            case BuiltinId::RadToDeg:
                sp[-1] = VMValue{sp[-1].as_double() * (180.0 / 3.14159265358979323846)};
                NOX_DISPATCH();
            default:
                break;
        }
        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();
        VMValue res = call_builtin(fiber, bid, argc, cur_span());
        restore_workspace();
        *sp++ = res;
        if (bid == BuiltinId::Str) {
            maybe_gc();
        }
        NOX_DISPATCH();
    }

    NOX_OP(Return) {
        const VMValue result = sp[-1];
        if (!fiber.defers.empty() && fiber.defers.back().frame_depth >= fiber.frames.size()) [[unlikely]] {
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            run_defers_for_frame(fiber, fiber.frames.size(), 0);
            restore_workspace();
        }
        if (!fiber.scoped_children.empty() && fiber.scoped_children.back().first >= fiber.frames.size()) [[unlikely]] {
            const std::size_t cur_depth = fiber.frames.size();
            std::vector<std::uint64_t> children;
            while (!fiber.scoped_children.empty() && fiber.scoped_children.back().first >= cur_depth) {
                children.push_back(fiber.scoped_children.back().second);
                fiber.scoped_children.pop_back();
            }
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            for (std::uint64_t cid : children) {
                cancel_fiber_tree(cid);
            }
            restore_workspace();
        }
        if (frame->is_transact) [[unlikely]] {
            --fiber.tx_depth;
            if (fiber.tx_depth == 0) {
                fiber.undo_log.clear();
            }
        }
        sp = bp;
        fiber.frames.pop_back();
        if (fiber.frames.size() == target_frame_depth) [[unlikely]] {
            sync_live_stack();
            fiber.result = result;
            return StepOutcome::Finished;
        }
        *sp++ = result;
        load_frame();
        NOX_DISPATCH();
    }

    // =========================================================================
    // STRUCTS, CLASSES & FIELDS
    // =========================================================================
    NOX_OP(Construct) {
        const std::uint16_t name_idx = read_u16();
        const std::uint8_t argc = *pc++;
        InlineCacheEntry& entry = ic[op_ip];

        const CompiledType* ctype = static_cast<const CompiledType*>(entry.ptr);
        if (!ctype) [[unlikely]] {
            const std::string& tname = std::get<std::string>(chunk->constants[name_idx]);
            auto it = module_.types.find(tname);
            if (it == module_.types.end()) fail_err(std::format("unknown type `{}`", tname));
            ctype = &it->second;
            entry.ptr = ctype;
        }

        // Inline zero-overhead fast path when all fields are supplied (Vec2, Enemy, Packet, etc.)!
        const std::size_t field_count = ctype->fields.size();
        if (argc == field_count) [[likely]] {
            SlottedObject* obj = (ctype->kind == TypeDeclKind::Struct)
                ? static_cast<SlottedObject*>(heap_.alloc_struct_fast(ctype->layout.get()))
                : static_cast<SlottedObject*>(heap_.alloc_instance_fast(ctype->layout.get()));
            VMValue* args = sp - argc;
            if (!ctype->has_float_fields) {
                for (std::size_t i = 0; i < field_count; ++i) {
                    obj->slot(i) = args[i];
                }
            } else {
                const auto& is_flt = ctype->layout->field_is_float;
                for (std::size_t i = 0; i < field_count; ++i) {
                    const VMValue v = args[i];
                    obj->slot(i) = (is_flt[i] && v.is_int()) ? VMValue{v.as_double()} : v;
                }
            }
            sp = args;
            *sp++ = VMValue{static_cast<ObjHeader*>(obj)};
            maybe_gc();
            NOX_DISPATCH();
        }

        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();
        VMValue inst = construct_instance(fiber, *ctype, argc, cur_span());
        restore_workspace();
        *sp++ = inst;
        maybe_gc();
        NOX_DISPATCH();
    }

    NOX_OP(CloneIfStruct) {
        if (sp[-1].is_struct()) {
            const auto* orig = static_cast<const ObjStruct*>(sp[-1].as_obj());
            auto* copy = heap_.clone_struct(orig);
            sp[-1] = VMValue{static_cast<ObjHeader*>(copy)};
            maybe_gc();
        }
        NOX_DISPATCH();
    }

    NOX_OP(GetField) {
        const std::uint16_t name_idx = read_u16();
        const VMValue obj_v = sp[-1];
        if (!obj_v.is_obj()) [[unlikely]] {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            fail_err(std::format("type `{}` has no field `{}`", obj_v.type_name(), fname));
        }
        const ObjHeader* hdr = obj_v.as_obj();
        if (hdr->kind == ObjKind::HostObject) [[unlikely]] {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            auto* hobj = static_cast<ObjHostObject*>(obj_v.as_obj());
            auto htit = host_types_.find(hobj->type_name);
            if (htit == host_types_.end()) fail_err(std::format("unknown host type `{}`", hobj->type_name));
            auto pit = htit->second.properties.find(fname);
            if (pit == htit->second.properties.end() || !pit->second.getter) {
                fail_err(std::format("host type `{}` has no readable property `{}`", hobj->type_name, fname));
            }
            --sp;
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            VMValue res = pit->second.getter(*this, *hobj, {});
            restore_workspace();
            *sp++ = res;
            maybe_gc();
            NOX_DISPATCH();
        }
        if (hdr->kind != ObjKind::Struct && hdr->kind != ObjKind::Instance) [[unlikely]] {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            fail_err(std::format("type `{}` has no field `{}`", obj_v.type_name(), fname));
        }
        const auto* sobj = static_cast<const SlottedObject*>(hdr);
        const TypeLayout* lay = sobj->layout;
        InlineCacheEntry& entry = ic[op_ip];
        if (entry.key == lay) [[likely]] {
            sp[-1] = sobj->slot(entry.slot);
        } else {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            auto idx = lay->find_slot(fname);
            if (!idx) fail_err(std::format("`{}` has no field `{}`", lay->type_name, fname));
            entry.key = lay;
            entry.slot = *idx;
            sp[-1] = sobj->slot(*idx);
        }
        NOX_DISPATCH();
    }

    NOX_OP(SetField) {
        const std::uint16_t name_idx = read_u16();
        VMValue val = *--sp;
        const VMValue obj_v = sp[-1];
        if (!obj_v.is_obj()) [[unlikely]] {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            fail_err(std::format("type `{}` has no mutable field `{}`", obj_v.type_name(), fname));
        }
        ObjHeader* hdr = obj_v.as_obj();
        if (hdr->kind == ObjKind::HostObject) [[unlikely]] {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            auto* hobj = static_cast<ObjHostObject*>(hdr);
            auto htit = host_types_.find(hobj->type_name);
            if (htit == host_types_.end()) fail_err(std::format("unknown host type `{}`", hobj->type_name));
            auto pit = htit->second.properties.find(fname);
            if (pit == htit->second.properties.end() || !pit->second.setter) {
                fail_err(std::format("host type `{}` has no writable property `{}`", hobj->type_name, fname));
            }
            const VMValue arg_arr[1] = {val};
            --sp;
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            (void)pit->second.setter(*this, *hobj, std::span<const VMValue>(arg_arr, 1));
            restore_workspace();
            *sp++ = val;
            maybe_gc();
            NOX_DISPATCH();
        }
        if (hdr->kind != ObjKind::Struct && hdr->kind != ObjKind::Instance) [[unlikely]] {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            fail_err(std::format("type `{}` has no mutable field `{}`", obj_v.type_name(), fname));
        }
        auto* sobj = static_cast<SlottedObject*>(hdr);
        const TypeLayout* lay = sobj->layout;
        InlineCacheEntry& entry = ic[op_ip];
        std::uint32_t slot_idx = 0;
        if (entry.key == lay) [[likely]] {
            slot_idx = entry.slot;
        } else {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            auto idx = lay->find_slot(fname);
            if (!idx) fail_err(std::format("`{}` has no field `{}`", lay->type_name, fname));
            entry.key = lay;
            entry.slot = *idx;
            slot_idx = *idx;
        }
        VMValue& dst = sobj->slot(slot_idx);
        if (fiber.tx_depth > 0) [[unlikely]] {
            fiber.undo_log.push_back(UndoEntry{
                .kind = UndoKind::SetField,
                .target = hdr,
                .slot = slot_idx,
                .old_val = dst,
            });
        }
        if (dst.is_float() && val.is_int()) val = VMValue{val.as_double()};
        if (heap_.is_marking()) [[unlikely]] heap_.mark_value(val);
        dst = val;
        sp[-1] = val;
        NOX_DISPATCH();
    }

    NOX_OP(CoerceFloat) {
        if (sp[-1].is_int()) sp[-1] = VMValue{sp[-1].as_double()};
        NOX_DISPATCH();
    }

    // =========================================================================
    // VERSE `<decides>` FAILURE HANDLING
    // =========================================================================
    NOX_OP(PushFailHandler) {
        const std::uint16_t catch_ip = read_u16();
        fiber.fail_handlers.push_back(FailHandler{
            .frame_depth = fiber.frames.size(),
            .stack_size = static_cast<std::size_t>(sp - stack_data),
            .catch_ip = catch_ip,
            .defer_depth = fiber.defers.size(),
            .undo_mark = fiber.undo_log.size(),
            .tx_depth = fiber.tx_depth,
        });
        NOX_DISPATCH();
    }
    NOX_OP(PopFailHandler) {
        if (!fiber.fail_handlers.empty()) fiber.fail_handlers.pop_back();
        NOX_DISPATCH();
    }
    NOX_OP(FailIfFalse) {
        if (sp[-1].is_none() || (sp[-1].is_bool() && !sp[-1].as_bool())) {
            if (!fiber.fail_handlers.empty() && fiber.undo_log.empty() && fiber.defers.empty()) [[likely]] {
                const FailHandler h = fiber.fail_handlers.back();
                fiber.fail_handlers.pop_back();
                fiber.tx_depth = h.tx_depth;
                fiber.frames.resize(h.frame_depth);
                sp = stack_data + h.stack_size;
                fiber.frames.back().ip = h.catch_ip;
                load_frame();
            } else {
                frame->ip = static_cast<std::size_t>(pc - code);
                sync_live_stack();
                trigger_failure(fiber, cur_span());
                restore_workspace();
            }
        }
        NOX_DISPATCH();
    }
    NOX_OP(FailIfNone) {
        if (sp[-1].is_none()) {
            if (!fiber.fail_handlers.empty() && fiber.undo_log.empty() && fiber.defers.empty()) [[likely]] {
                const FailHandler h = fiber.fail_handlers.back();
                fiber.fail_handlers.pop_back();
                fiber.tx_depth = h.tx_depth;
                fiber.frames.resize(h.frame_depth);
                sp = stack_data + h.stack_size;
                fiber.frames.back().ip = h.catch_ip;
                load_frame();
            } else {
                frame->ip = static_cast<std::size_t>(pc - code);
                sync_live_stack();
                trigger_failure(fiber, cur_span());
                restore_workspace();
            }
        }
        NOX_DISPATCH();
    }
    NOX_OP(PushDefer) {
        const std::string& fn_name = read_string_const();
        const std::uint8_t cap_argc = *pc++;
        const std::uint8_t scope_depth = *pc++;
        auto it = module_.functions.find(fn_name);
        if (it == module_.functions.end()) {
            fail_err(std::format("internal error: missing defer helper `{}`", fn_name));
        }
        VMValue* arg_ptr = sp - cap_argc;
        std::vector<VMValue> args(arg_ptr, sp);
        sp = arg_ptr;
        fiber.defers.push_back(DeferEntry{
            .frame_depth = fiber.frames.size(),
            .scope_depth = scope_depth,
            .fn = &it->second,
            .args = std::move(args),
        });
        NOX_DISPATCH();
    }
    NOX_OP(RunDefers) {
        const std::uint8_t min_scope = *pc++;
        if (!fiber.defers.empty()) {
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            run_defers_for_frame(fiber, fiber.frames.size(), min_scope);
            restore_workspace();
        }
        NOX_DISPATCH();
    }
    NOX_OP(MakeClosure) {
        const std::string& fn_name = read_string_const();
        const std::uint8_t cap_argc = *pc++;
        auto it = module_.functions.find(fn_name);
        if (it == module_.functions.end()) {
            fail_err(std::format("undefined closure function `{}`", fn_name));
        }
        VMValue* arg_ptr = sp - cap_argc;
        std::vector<VMValue> caps(arg_ptr, sp);
        sp = arg_ptr;
        auto* cl = heap_.alloc_closure(&it->second, fn_name, std::move(caps));
        *sp++ = VMValue{static_cast<ObjHeader*>(cl)};
        maybe_gc();
        NOX_DISPATCH();
    }
    NOX_OP(CallValue) {
        const std::uint8_t argc = *pc++;
        VMValue* new_bp = sp - argc - 1;
        const VMValue callee_v = new_bp[0];
        if (!callee_v.is_closure()) [[unlikely]] {
            fail_err(std::format("cannot call value of type `{}`", callee_v.type_name()));
        }
        const auto* closure = static_cast<const ObjClosure*>(callee_v.as_obj());
        const CompiledFunction* cl_fn = closure->fn;
        if (!cl_fn) {
            if (auto fit = module_.functions.find(closure->fn_name); fit != module_.functions.end()) {
                cl_fn = &fit->second;
            }
        }
        if (!cl_fn) fail_err(std::format("missing closure target `{}`", closure->fn_name));
        if (fiber.frames.size() >= kMaxCallFrames) [[unlikely]] {
            fail_err(std::format("maximum recursion depth ({}) exceeded", kMaxCallFrames));
        }
        const std::size_t cap_n = closure->captures.size();
        if (sp + cap_n + cl_fn->local_count + 64 > stack_end) [[unlikely]] {
            grow_stack(cap_n + cl_fn->local_count + 64);
            new_bp = sp - argc - 1;
        }
        if (cap_n == 0) {
            for (std::size_t i = 0; i < argc; ++i) {
                new_bp[i] = new_bp[1 + i];
            }
        } else {
            for (std::size_t i = argc; i-- > 0;) {
                new_bp[cap_n + i] = new_bp[1 + i];
            }
            for (std::size_t i = 0; i < cap_n; ++i) {
                new_bp[i] = closure->captures[i];
            }
        }
        const std::size_t total_passed = cap_n + argc;
        if (cl_fn->has_float_params) {
            for (std::size_t i = cap_n; i < total_passed && i < cl_fn->param_is_float.size(); ++i) {
                if (cl_fn->param_is_float[i] && new_bp[i].is_int()) {
                    new_bp[i] = VMValue{new_bp[i].as_double()};
                }
            }
        }
        if (cl_fn->local_count > total_passed) {
            for (std::size_t i = total_passed; i < cl_fn->local_count; ++i) {
                new_bp[i] = VMValue{};
            }
        }
        sp = new_bp + std::max<std::size_t>(cl_fn->local_count, total_passed);
        frame->ip = static_cast<std::size_t>(pc - code);
        fiber.frames.push_back(CallFrame{
            .function = cl_fn,
            .ip = 0,
            .stack_base = static_cast<std::size_t>(new_bp - stack_data),
        });
        load_frame();
        NOX_DISPATCH();
    }
    NOX_OP(ConnectSignal) {
        const std::string& sig_name = read_string_const();
        const VMValue handler_v = *--sp;
        const VMValue obj_v = sp[-1];
        if (!obj_v.is_instance()) {
            fail_err(std::format("cannot connect signal `{}` on non-instance `{}`", sig_name, obj_v.type_name()));
        }
        if (!handler_v.is_closure()) {
            fail_err(std::format("signal `{}.connect` expects a callback function, got `{}`", sig_name, handler_v.type_name()));
        }
        script_signal_listeners_.push_back(ScriptSignalSubscription{
            .instance = static_cast<ObjInstance*>(obj_v.as_obj()),
            .signal_name = sig_name,
            .handler = static_cast<ObjClosure*>(handler_v.as_obj()),
        });
        sp[-1] = VMValue{};
        NOX_DISPATCH();
    }

    // =========================================================================
    // SIGNALS & VERSE `<suspends>` STRUCTURED CONCURRENCY
    // =========================================================================
    NOX_OP(Sleep) {
        const double seconds = (*--sp).as_double();
        *sp++ = VMValue{};
        if (seconds > 0.0) {
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            fiber.wait_timer = seconds;
            fiber.state = FiberState::SuspendedTimer;
            return StepOutcome::Suspended;
        }
        NOX_DISPATCH();
    }
    NOX_OP(EmitSignal) {
        const std::string& sig_name = read_string_const();
        const std::uint8_t argc = *pc++;
        VMValue* base_ptr = sp - argc - 1;
        const VMValue obj = base_ptr[0];
        if (!obj.is_instance()) {
            fail_err(std::format("cannot emit signal `{}` on non-instance `{}`", sig_name, obj.type_name()));
        }
        auto* inst = static_cast<ObjInstance*>(obj.as_obj());
        std::vector<VMValue> args(base_ptr + 1, sp);
        sp = base_ptr;
        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();
        emit_signal(inst, sig_name, args);
        restore_workspace();
        *sp++ = VMValue{};
        NOX_DISPATCH();
    }
    NOX_OP(AwaitSignal) {
        const std::string& sig_name = read_string_const();
        const VMValue obj = *--sp;
        if (!obj.is_instance()) {
            fail_err(std::format("cannot await signal `{}` on non-instance `{}`", sig_name, obj.type_name()));
        }
        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();
        fiber.wait_signal_obj = static_cast<ObjInstance*>(obj.as_obj());
        fiber.wait_signal_name = sig_name;
        fiber.state = FiberState::SuspendedSignal;
        return StepOutcome::Suspended;
    }
    NOX_OP(Spawn) {
        const std::string& fn_name = read_string_const();
        const std::uint8_t cap_argc = *pc++;
        auto it = module_.functions.find(fn_name);
        if (it == module_.functions.end()) {
            fail_err(std::format("internal error: missing spawn helper `{}`", fn_name));
        }
        const CompiledFunction& helper = it->second;
        VMValue* arg_ptr = sp - cap_argc;

        Fiber* child = create_fiber();
        for (std::uint8_t i = 0; i < cap_argc; ++i) {
            VMValue v = arg_ptr[i];
            if (v.is_struct()) {
                const auto* orig = static_cast<const ObjStruct*>(v.as_obj());
                v = VMValue{static_cast<ObjHeader*>(heap_.clone_struct(orig))};
            }
            child->stack.push_back(v);
        }
        if (helper.local_count > cap_argc) {
            child->stack.resize(helper.local_count, VMValue{});
        }
        child->frames.push_back(CallFrame{
            .function = &helper,
            .ip = 0,
            .stack_base = 0,
        });
        sp = arg_ptr;
        *sp++ = VMValue{};
        NOX_DISPATCH();
    }
    NOX_OP(Branch) {
        const std::string& fn_name = read_string_const();
        const std::uint8_t cap_argc = *pc++;
        auto it = module_.functions.find(fn_name);
        if (it == module_.functions.end()) {
            fail_err(std::format("internal error: missing branch helper `{}`", fn_name));
        }
        const CompiledFunction& helper = it->second;
        VMValue* arg_ptr = sp - cap_argc;

        Fiber* child = create_fiber();
        for (std::uint8_t i = 0; i < cap_argc; ++i) {
            VMValue v = arg_ptr[i];
            if (v.is_struct()) {
                const auto* orig = static_cast<const ObjStruct*>(v.as_obj());
                v = VMValue{static_cast<ObjHeader*>(heap_.clone_struct(orig))};
            }
            child->stack.push_back(v);
        }
        if (helper.local_count > cap_argc) {
            child->stack.resize(helper.local_count, VMValue{});
        }
        child->frames.push_back(CallFrame{
            .function = &helper,
            .ip = 0,
            .stack_base = 0,
        });
        fiber.scoped_children.emplace_back(fiber.frames.size(), child->id);
        sp = arg_ptr;
        *sp++ = VMValue{};
        NOX_DISPATCH();
    }
    NOX_OP(JoinConcurrency) {
        const std::uint8_t mode = *pc++;
        const std::uint8_t branch_count = *pc++;
        const std::uint8_t cap_argc = *pc++;
        std::vector<const CompiledFunction*> branch_fns;
        branch_fns.reserve(branch_count);
        for (std::uint8_t b = 0; b < branch_count; ++b) {
            const std::string& bname = read_string_const();
            auto bit = module_.functions.find(bname);
            if (bit == module_.functions.end()) {
                fail_err(std::format("internal error: missing concurrency branch `{}`", bname));
            }
            branch_fns.push_back(&bit->second);
        }

        VMValue* arg_ptr = sp - cap_argc;
        std::vector<VMValue> captures(arg_ptr, sp);
        sp = arg_ptr;

        fiber.child_ids.clear();
        fiber.join_mode = mode;
        for (const CompiledFunction* bfn : branch_fns) {
            Fiber* child = create_fiber();
            for (VMValue v : captures) {
                if (v.is_struct()) {
                    const auto* orig = static_cast<const ObjStruct*>(v.as_obj());
                    v = VMValue{static_cast<ObjHeader*>(heap_.clone_struct(orig))};
                }
                child->stack.push_back(v);
            }
            if (bfn->local_count > cap_argc) {
                child->stack.resize(bfn->local_count, VMValue{});
            }
            child->frames.push_back(CallFrame{
                .function = bfn,
                .ip = 0,
                .stack_base = 0,
            });
            fiber.child_ids.push_back(child->id);
        }

        *sp++ = VMValue{};
        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();
        fiber.state = FiberState::SuspendedJoin;
        return StepOutcome::Suspended;
    }

    // =========================================================================
    // LISTS, MAPS & ENUMS
    // =========================================================================
    NOX_OP(MakeList) {
        const std::uint16_t count = read_u16();
        VMValue* base_ptr = sp - count;
        std::vector<VMValue> elems(base_ptr, sp);
        sp = base_ptr;
        auto* lst = heap_.alloc_list(std::move(elems));
        *sp++ = VMValue{static_cast<ObjHeader*>(lst)};
        maybe_gc();
        NOX_DISPATCH();
    }
    NOX_OP(MakeMap) {
        const std::uint16_t count = read_u16();
        VMValue* base_ptr = sp - static_cast<std::size_t>(count) * 2;
        FlatVMMap entries;
        if (count > 0) entries.reserve(count);
        for (std::uint16_t i = 0; i < count; ++i) {
            entries.set(base_ptr[static_cast<std::size_t>(i) * 2], base_ptr[static_cast<std::size_t>(i) * 2 + 1]);
        }
        sp = base_ptr;
        auto* m = heap_.alloc_map(std::move(entries));
        *sp++ = VMValue{static_cast<ObjHeader*>(m)};
        maybe_gc();
        NOX_DISPATCH();
    }
    NOX_OP(GetIndex) {
        const VMValue idx_v = *--sp;
        const VMValue list_v = sp[-1];
        if (!list_v.is_list()) [[unlikely]] fail_err("cannot index into non-list value");
        const auto* lst = static_cast<const ObjList*>(list_v.as_obj());
        const auto idx = idx_v.as_int();
        if (idx < 0 || static_cast<std::size_t>(idx) >= lst->elements.size()) [[unlikely]] {
            fail_err(std::format("list index {} out of bounds (length {})", idx, lst->elements.size()));
        }
        sp[-1] = lst->elements[static_cast<std::size_t>(idx)];
        NOX_DISPATCH();
    }
    NOX_OP(SetIndex) {
        const VMValue val = *--sp;
        const VMValue idx_v = *--sp;
        const VMValue col_v = sp[-1];
        if (col_v.is_list()) {
            auto* lst = static_cast<ObjList*>(col_v.as_obj());
            const auto idx = idx_v.as_int();
            if (idx < 0 || static_cast<std::size_t>(idx) >= lst->elements.size()) [[unlikely]] {
                fail_err(std::format("list index {} out of bounds (length {})", idx, lst->elements.size()));
            }
            if (fiber.tx_depth > 0) [[unlikely]] {
                fiber.undo_log.push_back(UndoEntry{
                    .kind = UndoKind::SetListElem,
                    .target = lst,
                    .slot = static_cast<std::uint32_t>(idx),
                    .old_val = lst->elements[static_cast<std::size_t>(idx)],
                });
            }
            if (heap_.is_marking()) [[unlikely]] heap_.mark_value(val);
            lst->elements[static_cast<std::size_t>(idx)] = val;
            sp[-1] = val;
        } else if (col_v.is_map()) {
            auto* m = static_cast<ObjMap*>(col_v.as_obj());
            if (fiber.tx_depth > 0) [[unlikely]] {
                const VMValue* prev = m->entries.find_ptr(idx_v);
                fiber.undo_log.push_back(UndoEntry{
                    .kind = UndoKind::MapEntry,
                    .target = m,
                    .key = idx_v,
                    .old_val = prev ? *prev : VMValue{},
                    .had_old = (prev != nullptr),
                });
            }
            if (heap_.is_marking()) [[unlikely]] {
                heap_.mark_value(idx_v);
                heap_.mark_value(val);
            }
            m->entries.set(idx_v, val);
            sp[-1] = val;
        } else {
            fail_err("cannot index-assign value");
        }
        NOX_DISPATCH();
    }
    NOX_OP(ListLen) {
        const VMValue col_v = sp[-1];
        if (col_v.is_list()) {
            sp[-1] = VMValue{static_cast<std::int64_t>(static_cast<const ObjList*>(col_v.as_obj())->elements.size())};
        } else if (col_v.is_map()) {
            sp[-1] = VMValue{static_cast<std::int64_t>(static_cast<const ObjMap*>(col_v.as_obj())->entries.size())};
        } else if (col_v.is_string()) {
            sp[-1] = VMValue{static_cast<std::int64_t>(static_cast<const ObjString*>(col_v.as_obj())->value.size())};
        } else {
            fail_err("expected string, list, or map for `len()`");
        }
        NOX_DISPATCH();
    }
    NOX_OP(ListPush) {
        const VMValue val = *--sp;
        const VMValue list_v = sp[-1];
        if (!list_v.is_list()) [[unlikely]] fail_err("expected list for `push()`");
        auto* lst = static_cast<ObjList*>(list_v.as_obj());
        if (fiber.tx_depth > 0) [[unlikely]] {
            fiber.undo_log.push_back(UndoEntry{
                .kind = UndoKind::ListPush,
                .target = lst,
            });
        }
        if (heap_.is_marking()) [[unlikely]] heap_.mark_value(val);
        lst->elements.push_back(val);
        sp[-1] = VMValue{};
        NOX_DISPATCH();
    }
    NOX_OP(ListPop) {
        const VMValue list_v = sp[-1];
        if (!list_v.is_list()) [[unlikely]] fail_err("expected list for `pop()`");
        auto* lst = static_cast<ObjList*>(list_v.as_obj());
        if (lst->elements.empty()) fail_err("cannot `pop()` from an empty list");
        if (fiber.tx_depth > 0) [[unlikely]] {
            fiber.undo_log.push_back(UndoEntry{
                .kind = UndoKind::ListSnapshot,
                .target = lst,
                .list_snapshot = lst->elements,
            });
        }
        sp[-1] = lst->elements.back();
        lst->elements.pop_back();
        NOX_DISPATCH();
    }
    NOX_OP(MapGet) {
        const VMValue key = *--sp;
        const VMValue map_v = *--sp;
        if (!map_v.is_map()) [[unlikely]] fail_err("expected map for `get()`");
        const auto* m = static_cast<const ObjMap*>(map_v.as_obj());
        if (const VMValue* found = m->entries.find_ptr(key)) [[likely]] {
            *sp++ = *found;
        } else if (!fiber.fail_handlers.empty() && fiber.undo_log.empty() && fiber.defers.empty()) [[likely]] {
            const FailHandler h = fiber.fail_handlers.back();
            fiber.fail_handlers.pop_back();
            fiber.tx_depth = h.tx_depth;
            fiber.frames.resize(h.frame_depth);
            sp = stack_data + h.stack_size;
            fiber.frames.back().ip = h.catch_ip;
            load_frame();
        } else {
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            trigger_failure(fiber, cur_span());
            restore_workspace();
        }
        NOX_DISPATCH();
    }
    NOX_OP(MapHas) {
        const VMValue key = *--sp;
        const VMValue map_v = sp[-1];
        if (!map_v.is_map()) [[unlikely]] fail_err("expected map for `has()`");
        sp[-1] = VMValue{static_cast<const ObjMap*>(map_v.as_obj())->entries.contains(key)};
        NOX_DISPATCH();
    }
    NOX_OP(MapRemove) {
        const VMValue key = *--sp;
        const VMValue map_v = sp[-1];
        if (!map_v.is_map()) [[unlikely]] fail_err("expected map for `remove()`");
        auto* m = static_cast<ObjMap*>(map_v.as_obj());
        if (fiber.tx_depth > 0) [[unlikely]] {
            if (const VMValue* prev = m->entries.find_ptr(key)) {
                fiber.undo_log.push_back(UndoEntry{
                    .kind = UndoKind::MapEntry,
                    .target = m,
                    .key = key,
                    .old_val = *prev,
                    .had_old = true,
                });
            }
        }
        sp[-1] = VMValue{m->entries.erase(key)};
        NOX_DISPATCH();
    }
    NOX_OP(MakeEnum) {
        const std::string& ename = read_string_const();
        const std::string& vname = read_string_const();
        const std::uint16_t tag = read_u16();
        auto* eobj = heap_.alloc_enum(ename, vname, static_cast<std::int32_t>(tag));
        *sp++ = VMValue{static_cast<ObjHeader*>(eobj)};
        maybe_gc();
        NOX_DISPATCH();
    }
    NOX_OP(MakeEnumPayload) {
        const std::string& ename = read_string_const();
        const std::string& vname = read_string_const();
        const std::uint16_t tag = read_u16();
        const std::uint8_t argc = *pc++;
        VMValue* arg_ptr = sp - argc;
        std::vector<VMValue> payload(arg_ptr, sp);
        sp = arg_ptr;
        auto* eobj = heap_.alloc_enum(ename, vname, static_cast<std::int32_t>(tag), std::move(payload));
        *sp++ = VMValue{static_cast<ObjHeader*>(eobj)};
        maybe_gc();
        NOX_DISPATCH();
    }
    NOX_OP(GetEnumTag) {
        const VMValue v = sp[-1];
        if (!v.is_enum()) [[unlikely]] fail_err("expected enum value for tag inspection");
        sp[-1] = VMValue{static_cast<std::int64_t>(static_cast<const ObjEnum*>(v.as_obj())->tag)};
        NOX_DISPATCH();
    }
    NOX_OP(GetEnumField) {
        const std::uint8_t idx = *pc++;
        const VMValue v = sp[-1];
        if (!v.is_enum()) [[unlikely]] fail_err("expected enum value for payload extraction");
        const auto* eobj = static_cast<const ObjEnum*>(v.as_obj());
        if (idx >= eobj->payload.size()) [[unlikely]] {
            fail_err(std::format("enum `{}::{}` payload index {} out of range", eobj->enum_name, eobj->variant_name, idx));
        }
        sp[-1] = eobj->payload[idx];
        NOX_DISPATCH();
    }
    NOX_OP(MakeWeak) {
        const VMValue v = sp[-1];
        if (!v.is_instance()) [[unlikely]] {
            fail_err(std::format("`Weak` requires a class instance, got `{}`", v.type_name()));
        }
        auto* inst = static_cast<ObjInstance*>(v.as_obj());
        auto* w = heap_.alloc_weak(inst->layout->type_name, inst);
        sp[-1] = VMValue{static_cast<ObjHeader*>(w)};
        maybe_gc();
        NOX_DISPATCH();
    }
    NOX_OP(GetLocalField) {
        const std::uint8_t slot = *pc++;
        const std::uint16_t name_idx = read_u16();
        const VMValue obj_v = bp[slot];
        if (!obj_v.is_obj()) [[unlikely]] {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            fail_err(std::format("type `{}` has no field `{}`", obj_v.type_name(), fname));
        }
        const ObjHeader* hdr = obj_v.as_obj();
        if (hdr->kind == ObjKind::Struct || hdr->kind == ObjKind::Instance) [[likely]] {
            const auto* sobj = static_cast<const SlottedObject*>(hdr);
            const TypeLayout* lay = sobj->layout;
            InlineCacheEntry& entry = ic[op_ip];
            if (entry.key == lay) [[likely]] {
                *sp++ = sobj->slot(entry.slot);
            } else {
                const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
                auto idx = lay->find_slot(fname);
                if (!idx) fail_err(std::format("`{}` has no field `{}`", lay->type_name, fname));
                entry.key = lay;
                entry.slot = *idx;
                *sp++ = sobj->slot(*idx);
            }
            NOX_DISPATCH();
        }
        if (hdr->kind == ObjKind::HostObject) {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            auto* hobj = static_cast<ObjHostObject*>(obj_v.as_obj());
            auto htit = host_types_.find(hobj->type_name);
            if (htit == host_types_.end()) fail_err(std::format("unknown host type `{}`", hobj->type_name));
            auto pit = htit->second.properties.find(fname);
            if (pit == htit->second.properties.end() || !pit->second.getter) {
                fail_err(std::format("host type `{}` has no readable property `{}`", hobj->type_name, fname));
            }
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            VMValue res = pit->second.getter(*this, *hobj, {});
            restore_workspace();
            *sp++ = res;
            maybe_gc();
            NOX_DISPATCH();
        }
        const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
        fail_err(std::format("type `{}` has no field `{}`", obj_v.type_name(), fname));
    }
    NOX_OP(SetSelfField) {
        const std::uint16_t name_idx = read_u16();
        VMValue val = sp[-1];
        ObjHeader* hdr = bp[0].as_obj();
        auto* sobj = static_cast<SlottedObject*>(hdr);
        const TypeLayout* lay = sobj->layout;
        InlineCacheEntry& entry = ic[op_ip];
        std::uint32_t slot_idx = 0;
        if (entry.key == lay) [[likely]] {
            slot_idx = entry.slot;
        } else {
            const std::string& fname = std::get<std::string>(chunk->constants[name_idx]);
            auto idx = lay->find_slot(fname);
            if (!idx) fail_err(std::format("`{}` has no field `{}`", lay->type_name, fname));
            entry.key = lay;
            entry.slot = *idx;
            slot_idx = *idx;
        }
        VMValue& dst = sobj->slot(slot_idx);
        if (fiber.tx_depth > 0) [[unlikely]] {
            fiber.undo_log.push_back(UndoEntry{
                .kind = UndoKind::SetField,
                .target = hdr,
                .slot = slot_idx,
                .old_val = dst,
            });
        }
        if (dst.is_float() && val.is_int()) [[unlikely]] val = VMValue{val.as_double()};
        if (heap_.is_marking()) [[unlikely]] heap_.mark_value(val);
        dst = val;
        sp[-1] = val;
        NOX_DISPATCH();
    }
    NOX_OP(ListIterNext) {
        const std::uint8_t list_slot = *pc++;
        const std::uint8_t idx_slot = *pc++;
        const std::uint8_t var_slot = *pc++;
        const std::uint16_t exit_ip = read_u16();
        const VMValue list_v = bp[list_slot];
        if (!list_v.is_list()) [[unlikely]] fail_err("cannot iterate over non-list value");
        const auto* lst = static_cast<const ObjList*>(list_v.as_obj());
        const std::int64_t idx = bp[idx_slot].as_int();
        if (static_cast<std::size_t>(idx) >= lst->elements.size()) [[unlikely]] {
            pc = code + exit_ip;
            NOX_DISPATCH();
        }
        VMValue elem = lst->elements[static_cast<std::size_t>(idx)];
        if (elem.is_struct()) [[unlikely]] {
            elem = VMValue{static_cast<ObjHeader*>(heap_.clone_struct(static_cast<const ObjStruct*>(elem.as_obj())))};
            maybe_gc();
        }
        bp[var_slot] = elem;
        bp[idx_slot] = VMValue{idx + 1};
        NOX_DISPATCH();
    }
    NOX_OP(FromJson) {
        const std::string& target_type = read_string_const();
        const VMValue str_v = *--sp;
        if (!str_v.is_string()) [[unlikely]] {
            fail_err(std::format("`from_json` expects `string`, got `{}`", str_v.type_name()));
        }
        const std::string json_copy = static_cast<const ObjString*>(str_v.as_obj())->value;
        frame->ip = static_cast<std::size_t>(pc - code);
        sync_live_stack();
        auto parsed = parse_json_into_type(fiber, json_copy, target_type);
        restore_workspace();
        if (parsed) {
            *sp++ = *parsed;
            maybe_gc();
        } else {
            frame->ip = static_cast<std::size_t>(pc - code);
            sync_live_stack();
            trigger_failure(fiber, cur_span());
            restore_workspace();
        }
        NOX_DISPATCH();
    }

#if !NOX_USE_COMPUTED_GOTO
        }
    }
#endif
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

} // namespace nox
