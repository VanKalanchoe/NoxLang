#include "nox/vm.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>
#include <random>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace nox {

namespace {

constexpr std::size_t kMaxCallFrames = 512;

struct VMRuntimeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

VMValue coerce_to_type(const VMValue& val, const std::string& target_type) {
    if (target_type == "float" && val.is_int()) {
        return VMValue{val.as_double()};
    }
    return val;
}

std::string json_escape_string(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::mt19937_64& nox_vm_rng() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    return rng;
}

std::string format_vm_value(const VMValue& val, std::string_view spec) {
    if (spec.empty()) return val.to_string();
    // Fixed decimal precision: `.2` or `.2f`
    if (spec.front() == '.') {
        std::string_view digits = spec.substr(1);
        if (!digits.empty() && (digits.back() == 'f' || digits.back() == 'F')) {
            digits.remove_suffix(1);
        }
        int prec = 0;
        bool ok = !digits.empty();
        for (char c : digits) {
            if (!std::isdigit(static_cast<unsigned char>(c))) { ok = false; break; }
            prec = prec * 10 + (c - '0');
        }
        if (ok && val.is_number()) {
            return std::format("{:.{}f}", val.as_double(), prec);
        }
    }
    // Hexadecimal: `x` or `X`
    if ((spec == "x" || spec == "X") && val.is_int()) {
        const auto u = static_cast<std::uint64_t>(val.as_int());
        return spec == "x" ? std::format("{:x}", u) : std::format("{:X}", u);
    }
    // Zero-padded width: `04`
    if (spec.size() >= 2 && spec.front() == '0' && val.is_int()) {
        int width = 0;
        bool ok = true;
        for (std::size_t i = 1; i < spec.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(spec[i]))) { ok = false; break; }
            width = width * 10 + (spec[i] - '0');
        }
        if (ok) {
            return std::format("{:0{}}", val.as_int(), width);
        }
    }
    // Alignment padding: `>8` or `<8`
    if (spec.size() >= 2 && (spec.front() == '>' || spec.front() == '<')) {
        int width = 0;
        bool ok = true;
        for (std::size_t i = 1; i < spec.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(spec[i]))) { ok = false; break; }
            width = width * 10 + (spec[i] - '0');
        }
        if (ok) {
            std::string s = val.to_string();
            if (static_cast<int>(s.size()) >= width) return s;
            const std::size_t pad = static_cast<std::size_t>(width) - s.size();
            return (spec.front() == '>') ? (std::string(pad, ' ') + s) : (s + std::string(pad, ' '));
        }
    }
    return val.to_string();
}

std::string vm_value_to_json(const VMValue& val, int depth = 0) {
    if (depth > 64) return "null";
    if (val.is_none() || val.is_void()) return "null";
    if (val.is_bool()) return val.as_bool() ? "true" : "false";
    if (val.is_int()) return std::to_string(val.as_int());
    if (val.is_float()) return std::format("{:g}", val.as_float_raw());
    if (val.is_obj()) {
        const ObjHeader* obj = val.as_obj();
        if (!obj) return "null";
        switch (obj->kind) {
            case ObjKind::String:
                return json_escape_string(static_cast<const ObjString*>(obj)->value);
            case ObjKind::List: {
                const auto* lst = static_cast<const ObjList*>(obj);
                std::string out = "[";
                for (std::size_t i = 0; i < lst->elements.size(); ++i) {
                    if (i > 0) out += ",";
                    out += vm_value_to_json(lst->elements[i], depth + 1);
                }
                out += "]";
                return out;
            }
            case ObjKind::Map: {
                const auto* m = static_cast<const ObjMap*>(obj);
                std::vector<std::pair<std::string, VMValue>> items;
                items.reserve(m->entries.size());
                m->entries.for_each([&](const VMValue& k, const VMValue& v) {
                    items.emplace_back(k.to_string(), v);
                });
                std::sort(items.begin(), items.end(),
                    [](const auto& a, const auto& b) { return a.first < b.first; });
                std::string out = "{";
                for (std::size_t i = 0; i < items.size(); ++i) {
                    if (i > 0) out += ",";
                    out += json_escape_string(items[i].first) + ":" + vm_value_to_json(items[i].second, depth + 1);
                }
                out += "}";
                return out;
            }
            case ObjKind::Struct:
            case ObjKind::Instance: {
                const auto* s = static_cast<const SlottedObject*>(obj);
                std::string out = "{";
                for (std::size_t i = 0; i < s->slot_count; ++i) {
                    if (i > 0) out += ",";
                    out += json_escape_string(s->layout->field_names[i]) + ":" + vm_value_to_json(s->slot(i), depth + 1);
                }
                out += "}";
                return out;
            }
            case ObjKind::Enum:
                return json_escape_string(val.to_string());
            case ObjKind::WeakRef:
            case ObjKind::Closure:
            case ObjKind::HostObject:
                return "null";
        }
    }
    return "null";
}

} // namespace

VM::VM(std::ostream& out) : out_(out) {}

void VM::register_host(const HostRegistry& host) {
    for (const auto& [name, binding] : host.all()) {
        host_functions_[name] = binding.callback;
    }
    for (const auto& [tname, tbinding] : host.all_types()) {
        host_types_[tname] = tbinding;
    }
}

void VM::bind_function(std::string name, HostCallback callback) {
    host_functions_[std::move(name)] = std::move(callback);
}

VMValue VM::make_host_object(std::string type_name, void* native_ptr, std::uint64_t handle_id) {
    auto* obj = heap_.alloc_host_object(std::move(type_name), native_ptr, handle_id);
    return VMValue{static_cast<ObjHeader*>(obj)};
}

void VM::prepare_module() {
    auto prep_fn = [](auto&& self, CompiledFunction& fn, const TypeLayout* owner_layout = nullptr) -> void {
        fn.param_count = static_cast<std::uint16_t>(fn.param_names.size());
        fn.param_is_float.resize(fn.param_types.size());
        fn.float_param_mask = 0;
        fn.has_float_params = false;
        for (std::size_t i = 0; i < fn.param_types.size(); ++i) {
            const bool is_f = (fn.param_types[i] == "float");
            fn.param_is_float[i] = is_f;
            if (is_f) {
                fn.has_float_params = true;
                if (i < 64) fn.float_param_mask |= (1ULL << i);
            }
        }
        fn.getter_field_slot = -1;
        fn.getter_coerces_float = false;
        if (owner_layout && fn.is_method && fn.param_count == 0 && !fn.decides && !fn.suspends && !fn.transacts) {
            const auto& code = fn.chunk.code;
            // Detect `[GetSelfField idx, Return]` or `[GetSelfField idx, CoerceFloat, Return]`
            if (code.size() == 4 &&
                static_cast<OpCode>(code[0]) == OpCode::GetSelfField &&
                static_cast<OpCode>(code[3]) == OpCode::Return) {
                const std::uint16_t cidx = fn.chunk.read_u16(1);
                if (cidx < fn.chunk.constants.size() && std::holds_alternative<std::string>(fn.chunk.constants[cidx])) {
                    if (auto slot = owner_layout->find_slot(std::get<std::string>(fn.chunk.constants[cidx]))) {
                        fn.getter_field_slot = static_cast<std::int32_t>(*slot);
                    }
                }
            } else if (code.size() == 5 &&
                       static_cast<OpCode>(code[0]) == OpCode::GetSelfField &&
                       static_cast<OpCode>(code[3]) == OpCode::CoerceFloat &&
                       static_cast<OpCode>(code[4]) == OpCode::Return) {
                const std::uint16_t cidx = fn.chunk.read_u16(1);
                if (cidx < fn.chunk.constants.size() && std::holds_alternative<std::string>(fn.chunk.constants[cidx])) {
                    if (auto slot = owner_layout->find_slot(std::get<std::string>(fn.chunk.constants[cidx]))) {
                        fn.getter_field_slot = static_cast<std::int32_t>(*slot);
                        fn.getter_coerces_float = true;
                    }
                }
            }
        }
        fn.chunk.fast_constants.resize(fn.chunk.constants.size());
        for (std::size_t i = 0; i < fn.chunk.constants.size(); ++i) {
            const auto& c = fn.chunk.constants[i];
            if (std::holds_alternative<std::int64_t>(c)) {
                fn.chunk.fast_constants[i] = VMValue{std::get<std::int64_t>(c)};
            } else if (std::holds_alternative<double>(c)) {
                fn.chunk.fast_constants[i] = VMValue{std::get<double>(c)};
            } else {
                fn.chunk.fast_constants[i] = VMValue{};
            }
        }
        fn.chunk.ic.assign(fn.chunk.code.size(), InlineCacheEntry{});
        for (auto& def : fn.param_defaults) {
            if (def) self(self, *def, nullptr);
        }
    };

    prep_fn(prep_fn, module_.top_level);
    for (auto& [_, fn] : module_.functions) {
        prep_fn(prep_fn, fn);
    }
    for (auto& [_, ctype] : module_.types) {
        std::vector<std::string> names;
        std::vector<bool> is_float;
        names.reserve(ctype.fields.size());
        is_float.reserve(ctype.fields.size());
        ctype.has_float_fields = false;
        for (auto& f : ctype.fields) {
            names.push_back(f.name);
            const bool flt = (f.type_name == "float");
            is_float.push_back(flt);
            if (flt) ctype.has_float_fields = true;
            if (f.default_fn) {
                prep_fn(prep_fn, *f.default_fn);
            }
        }
        ctype.layout = TypeLayout::make(ctype.name, std::move(names), std::move(is_float), &ctype);
        (void)heap_.retain_layout(ctype.layout);
        for (auto& [_, m] : ctype.methods) {
            prep_fn(prep_fn, m, ctype.layout.get());
        }
    }
}

void VM::load(CompiledModule module) {
    module_ = std::move(module);
    prepare_module();
    has_module_ = true;
    fibers_.clear();
    globals_.clear();
    signal_listeners_.clear();
    script_signal_listeners_.clear();
    pinned_instances_.clear();
    instructions_executed_ = 0;
}

void VM::mark_roots() {
    auto mark_fiber = [&](const Fiber& fiber) {
        for (const auto& val : fiber.stack) {
            heap_.mark_value(val);
        }
        if (fiber.wait_signal_obj) {
            heap_.mark_object(fiber.wait_signal_obj);
        }
        for (const auto& d : fiber.defers) {
            for (const auto& arg : d.args) {
                heap_.mark_value(arg);
            }
        }
        for (const auto& u : fiber.undo_log) {
            if (u.target) heap_.mark_object(u.target);
            heap_.mark_value(u.key);
            heap_.mark_value(u.old_val);
            for (const auto& lv : u.list_snapshot) heap_.mark_value(lv);
            for (const auto& [mk, mv] : u.map_snapshot) {
                heap_.mark_value(mk);
                heap_.mark_value(mv);
            }
        }
        heap_.mark_value(fiber.result);
    };
    if (!call_fiber_.frames.empty()) {
        mark_fiber(call_fiber_);
    }
    for (const auto& fiber : fibers_) {
        if (fiber->state == FiberState::Completed || fiber->state == FiberState::Cancelled) {
            continue;
        }
        mark_fiber(*fiber);
    }
    for (const auto& [_, val] : globals_) {
        heap_.mark_value(val);
    }
    for (const auto& sub : script_signal_listeners_) {
        if (sub.instance) heap_.mark_object(sub.instance);
        if (sub.handler) heap_.mark_object(sub.handler);
    }
    for (ObjInstance* inst : pinned_instances_) {
        if (inst) heap_.mark_object(inst);
    }
}

std::size_t VM::collect_garbage() {
    if (profiling_enabled_) [[unlikely]] {
        const auto t0 = std::chrono::steady_clock::now();
        mark_roots();
        const std::size_t freed = heap_.finish_collection();
        const auto t1 = std::chrono::steady_clock::now();
        ++prof_gc_runs_;
        prof_gc_total_ms_ += std::chrono::duration<double, std::milli>(t1 - t0).count();
        return freed;
    }
    mark_roots();
    return heap_.finish_collection();
}

void VM::reset_profile() {
    prof_total_ms_ = 0.0;
    prof_gc_runs_ = 0;
    prof_gc_total_ms_ = 0.0;
    prof_peak_fibers_ = 0;
    prof_functions_.clear();
}

VMProfileReport VM::profile_report() const {
    VMProfileReport rep;
    rep.total_ms = prof_total_ms_;
    rep.instructions = instructions_executed_;
    rep.gc_runs = prof_gc_runs_;
    rep.gc_total_ms = prof_gc_total_ms_;
    rep.peak_fibers = prof_peak_fibers_;
    rep.functions.reserve(prof_functions_.size());
    for (const auto& [_, st] : prof_functions_) {
        rep.functions.push_back(st);
    }
    std::sort(rep.functions.begin(), rep.functions.end(), [](const ProfileFunctionStats& a, const ProfileFunctionStats& b) {
        if (a.self_ms != b.self_ms) return a.self_ms > b.self_ms;
        return a.calls > b.calls;
    });
    return rep;
}

bool VM::gc_step(std::size_t work_budget) {
    if (work_budget == 0) work_budget = 1;
    switch (heap_.phase()) {
        case GCPhase::Idle:
            heap_.begin_incremental_marking();
            mark_roots();
            if (heap_.step_mark(work_budget)) {
                mark_roots();
                heap_.begin_incremental_sweep();
            }
            return false;
        case GCPhase::Marking:
            if (heap_.step_mark(work_budget)) {
                // Atomic remark pass before entering sweep guarantees tri-color soundness
                mark_roots();
                heap_.begin_incremental_sweep();
            }
            return false;
        case GCPhase::Sweeping:
            return heap_.step_sweep(work_budget);
    }
    return true;
}

void VM::maybe_collect_garbage() {
    if (heap_.should_collect()) {
        (void)collect_garbage();
    }
}

VM::Fiber* VM::create_fiber() {
    auto f = std::make_unique<Fiber>();
    f->id = next_fiber_id_++;
    f->stack.reserve(4096);
    f->frames.reserve(64);
    Fiber* raw = f.get();
    fibers_.push_back(std::move(f));
    if (profiling_enabled_) [[unlikely]] {
        prof_peak_fibers_ = std::max(prof_peak_fibers_, active_fiber_count());
    }
    return raw;
}

VM::Fiber* VM::find_fiber(std::uint64_t id) {
    for (auto& f : fibers_) {
        if (f->id == id) {
            return f.get();
        }
    }
    return nullptr;
}

void VM::cancel_fiber_tree(std::uint64_t id) {
    Fiber* f = find_fiber(id);
    if (!f || f->state == FiberState::Completed || f->state == FiberState::Cancelled) {
        return;
    }
    std::vector<std::uint64_t> all_children = f->child_ids;
    f->child_ids.clear();
    for (const auto& [_, sid] : f->scoped_children) {
        all_children.push_back(sid);
    }
    f->scoped_children.clear();
    for (std::uint64_t cid : all_children) {
        cancel_fiber_tree(cid);
    }
    f = find_fiber(id);
    if (f && !f->defers.empty()) {
        run_defers_down_to(*f, 0);
    }
    f = find_fiber(id);
    if (f) {
        f->state = FiberState::Cancelled;
        f->wait_signal_obj = nullptr;
        f->wait_signal_name.clear();
    }
}

void VM::prune_finished_fibers() {
    // Keep any completed child fiber still referenced by an active parent join; remove everything else finished.
    std::unordered_set<std::uint64_t> referenced;
    for (const auto& f : fibers_) {
        if (f->state == FiberState::SuspendedJoin) {
            for (std::uint64_t cid : f->child_ids) {
                referenced.insert(cid);
            }
        }
    }
    std::erase_if(fibers_, [&](const std::unique_ptr<Fiber>& f) {
        return (f->state == FiberState::Completed || f->state == FiberState::Cancelled) &&
               !referenced.contains(f->id);
    });
}

std::size_t VM::active_fiber_count() const noexcept {
    std::size_t count = 0;
    for (const auto& f : fibers_) {
        if (f->state != FiberState::Completed && f->state != FiberState::Cancelled) {
            ++count;
        }
    }
    return count;
}

void VM::on_signal(ObjInstance* instance, std::string signal_name, SignalListener listener) {
    signal_listeners_.push_back(SignalSubscription{
        .instance = instance,
        .signal_name = std::move(signal_name),
        .listener = std::move(listener),
    });
}

void VM::emit_signal(ObjInstance* instance, const std::string& signal_name, const std::vector<VMValue>& args) {
    // 1. Notify C++ host listeners (snapshot matching listeners so callbacks may safely add listeners)
    std::vector<SignalListener> to_notify;
    for (const auto& sub : signal_listeners_) {
        if (sub.instance == instance && sub.signal_name == signal_name) {
            to_notify.push_back(sub.listener);
        }
    }
    for (auto& cb : to_notify) {
        cb(*this, args);
    }

    // 1.5. Invoke in-script `signal.connect(fn)` closure subscribers!
    std::vector<ObjClosure*> script_handlers;
    for (const auto& sub : script_signal_listeners_) {
        if (sub.instance == instance && sub.signal_name == signal_name && sub.handler) {
            script_handlers.push_back(sub.handler);
        }
    }
    for (ObjClosure* closure : script_handlers) {
        const CompiledFunction* callee = closure->fn;
        if (!callee) {
            if (auto fit = module_.functions.find(closure->fn_name); fit != module_.functions.end()) {
                callee = &fit->second;
            }
        }
        if (!callee) continue;
        Fiber temp;
        for (const VMValue& cap : closure->captures) {
            temp.stack.push_back(cap);
        }
        for (std::size_t i = 0; i < args.size(); ++i) {
            VMValue a = args[i];
            const std::size_t pidx = closure->captures.size() + i;
            if (pidx < callee->param_is_float.size() && callee->param_is_float[pidx] && a.is_int()) {
                a = VMValue{a.as_double()};
            }
            temp.stack.push_back(a);
        }
        if (callee->local_count > temp.stack.size()) {
            temp.stack.resize(callee->local_count, VMValue{});
        }
        temp.frames.push_back(CallFrame{
            .function = callee,
            .ip = 0,
            .stack_base = 0,
        });
        (void)step_fiber(temp, 0);
    }

    // 2. Wake all suspended NoxLang fibers awaiting `(instance, signal_name)`
    const VMValue payload = args.empty() ? VMValue{} : args[0];
    for (auto& f : fibers_) {
        if (f->state == FiberState::SuspendedSignal &&
            f->wait_signal_obj == instance &&
            f->wait_signal_name == signal_name) {
            f->wait_signal_obj = nullptr;
            f->wait_signal_name.clear();
            f->stack.push_back(payload);
            f->state = FiberState::Ready;
        }
    }
}

std::vector<ExportedFieldInfo> VM::get_exported_fields(const ObjInstance* instance) const {
    std::vector<ExportedFieldInfo> out;
    if (!instance || !instance->layout || !has_module_) {
        return out;
    }
    auto tit = module_.types.find(instance->layout->type_name);
    if (tit == module_.types.end()) {
        return out;
    }
    for (const auto& field : tit->second.fields) {
        const bool is_exported = std::any_of(
            field.attributes.begin(),
            field.attributes.end(),
            [](const std::string& a) { return a == "export"; }
        );
        if (!is_exported) {
            continue;
        }
        VMValue val = instance->find_field(field.name).value_or(VMValue{});
        ExportedFieldInfo info{
            .name = field.name,
            .type_name = field.type_name,
            .value = val,
            .min = std::nullopt,
            .max = std::nullopt,
            .step = std::nullopt,
            .category = {},
            .metadata = field.export_meta,
        };
        auto try_parse_num = [&](const char* key) -> std::optional<double> {
            if (auto mit = field.export_meta.find(key); mit != field.export_meta.end()) {
                try {
                    return std::stod(mit->second);
                } catch (...) {}
            }
            return std::nullopt;
        };
        info.min = try_parse_num("min");
        info.max = try_parse_num("max");
        info.step = try_parse_num("step");
        if (auto cit = field.export_meta.find("category"); cit != field.export_meta.end()) {
            info.category = cit->second;
        }
        out.push_back(std::move(info));
    }
    return out;
}

std::optional<VMValue> VM::get_field(const ObjInstance* instance, const std::string& field_name) const {
    if (!instance) {
        return std::nullopt;
    }
    return instance->find_field(field_name);
}

bool VM::set_field(ObjInstance* instance, const std::string& field_name, VMValue value) {
    if (!instance || !instance->layout) {
        return false;
    }
    auto idx = instance->layout->find_slot(field_name);
    if (!idx) {
        return false;
    }
    VMValue& target = instance->slot(*idx);
    if (target.is_float() && value.is_int()) {
        target = VMValue{value.as_double()};
    } else {
        target = std::move(value);
    }
    return true;
}

std::optional<VMValue> VM::get_global(const std::string& name) const {
    if (auto it = globals_.find(name); it != globals_.end()) {
        return it->second;
    }
    return std::nullopt;
}

void VM::set_global(const std::string& name, VMValue value) {
    globals_[name] = std::move(value);
}

void VM::report_error(SourceSpan span, std::string message, std::string hint) {
    if (active_diagnostics_) {
        active_diagnostics_->error(span, message, std::move(hint));
    }
    throw VMRuntimeError(std::move(message));
}

void VM::run_defers_for_frame(Fiber& fiber, std::size_t frame_depth, std::size_t min_scope) {
    while (!fiber.defers.empty()) {
        const auto& back = fiber.defers.back();
        if (back.frame_depth < frame_depth) break;
        if (back.frame_depth == frame_depth && back.scope_depth < min_scope) break;
        DeferEntry entry = std::move(fiber.defers.back());
        fiber.defers.pop_back();
        if (!entry.fn) continue;
        const std::size_t target_depth = fiber.frames.size();
        const std::size_t base = fiber.stack.size();
        for (const VMValue& v : entry.args) {
            fiber.stack.push_back(v);
        }
        if (entry.fn->local_count > entry.args.size()) {
            fiber.stack.resize(base + entry.fn->local_count, VMValue{});
        }
        fiber.frames.push_back(CallFrame{
            .function = entry.fn,
            .ip = 0,
            .stack_base = base,
        });
        (void)step_fiber(fiber, target_depth);
    }
}

void VM::run_defers_down_to(Fiber& fiber, std::size_t target_count) {
    while (fiber.defers.size() > target_count) {
        DeferEntry entry = std::move(fiber.defers.back());
        fiber.defers.pop_back();
        if (!entry.fn) continue;
        const std::size_t target_depth = fiber.frames.size();
        const std::size_t base = fiber.stack.size();
        for (const VMValue& v : entry.args) {
            fiber.stack.push_back(v);
        }
        if (entry.fn->local_count > entry.args.size()) {
            fiber.stack.resize(base + entry.fn->local_count, VMValue{});
        }
        fiber.frames.push_back(CallFrame{
            .function = entry.fn,
            .ip = 0,
            .stack_base = base,
        });
        (void)step_fiber(fiber, target_depth);
    }
}

void VM::rollback_undo_to(Fiber& fiber, std::size_t mark) {
    while (fiber.undo_log.size() > mark) {
        UndoEntry e = std::move(fiber.undo_log.back());
        fiber.undo_log.pop_back();
        switch (e.kind) {
            case UndoKind::SetField:
                if (e.target && (e.target->kind == ObjKind::Instance || e.target->kind == ObjKind::Struct)) {
                    static_cast<SlottedObject*>(e.target)->slot(e.slot) = e.old_val;
                }
                break;
            case UndoKind::SetGlobal:
                globals_[e.global_name] = e.old_val;
                break;
            case UndoKind::SetListElem:
                if (e.target && e.target->kind == ObjKind::List) {
                    auto* lst = static_cast<ObjList*>(e.target);
                    if (e.slot < lst->elements.size()) lst->elements[e.slot] = e.old_val;
                }
                break;
            case UndoKind::ListPush:
                if (e.target && e.target->kind == ObjKind::List) {
                    auto* lst = static_cast<ObjList*>(e.target);
                    if (!lst->elements.empty()) lst->elements.pop_back();
                }
                break;
            case UndoKind::ListSnapshot:
                if (e.target && e.target->kind == ObjKind::List) {
                    static_cast<ObjList*>(e.target)->elements = std::move(e.list_snapshot);
                }
                break;
            case UndoKind::MapEntry:
                if (e.target && e.target->kind == ObjKind::Map) {
                    auto* m = static_cast<ObjMap*>(e.target);
                    if (e.had_old) m->entries.set(e.key, e.old_val);
                    else m->entries.erase(e.key);
                }
                break;
            case UndoKind::MapSnapshot:
                if (e.target && e.target->kind == ObjKind::Map) {
                    auto* m = static_cast<ObjMap*>(e.target);
                    m->entries.clear();
                    for (auto& [k, v] : e.map_snapshot) m->entries.set(k, v);
                }
                break;
        }
    }
}

void VM::trigger_failure(Fiber& fiber, SourceSpan span) {
    if (fiber.fail_handlers.empty()) {
        report_error(span, "unhandled `<decides>` failure");
    }
    const FailHandler handler = fiber.fail_handlers.back();
    fiber.fail_handlers.pop_back();

    // Verse `<transacts>`: undo all recorded state mutations on failure BEFORE running defers/unwinding!
    if (fiber.undo_log.size() > handler.undo_mark) {
        rollback_undo_to(fiber, handler.undo_mark);
    }
    fiber.tx_depth = handler.tx_depth;
    if (fiber.tx_depth == 0) {
        fiber.undo_log.clear();
    }

    run_defers_down_to(fiber, handler.defer_depth);

    fiber.frames.resize(handler.frame_depth);
    fiber.stack.resize(handler.stack_size);
    fiber.frames.back().ip = handler.catch_ip;
}

void VM::drain_scheduler() {
    bool made_progress = true;
    while (made_progress) {
        made_progress = false;

        // Snapshot IDs because stepping a fiber may spawn new fibers!
        std::vector<std::uint64_t> ids;
        ids.reserve(fibers_.size());
        for (const auto& f : fibers_) {
            ids.push_back(f->id);
        }

        // 1. Step all Ready fibers until they either Complete or Suspend
        for (std::uint64_t id : ids) {
            Fiber* f = find_fiber(id);
            if (!f || f->state != FiberState::Ready) {
                continue;
            }
            made_progress = true;
            const StepOutcome outcome = step_fiber(*f, 0);
            if (outcome == StepOutcome::Finished) {
                f->state = FiberState::Completed;
            }
        }

        // 2. Resolve any `race` / `sync` / `rush` parent joins whose children have satisfied the join condition
        for (auto& f : fibers_) {
            if (f->state != FiberState::SuspendedJoin) {
                continue;
            }
            if (f->join_mode == 0 || f->join_mode == 2) {
                // `race` (0) or `rush` (2): resume as soon as ANY child finishes
                std::uint64_t winner = 0;
                for (std::uint64_t cid : f->child_ids) {
                    const Fiber* child = find_fiber(cid);
                    if (!child || child->state == FiberState::Completed) {
                        winner = cid;
                        break;
                    }
                }
                if (winner != 0) {
                    const auto siblings = f->child_ids;
                    f->child_ids.clear();
                    if (f->join_mode == 0) {
                        // `race`: cancel all losing siblings immediately!
                        for (std::uint64_t cid : siblings) {
                            if (cid != winner) {
                                cancel_fiber_tree(cid);
                            }
                        }
                    } else {
                        // `rush`: keep slower siblings running scoped to the enclosing frame!
                        if (!f->frames.empty()) {
                            const std::size_t fd = f->frames.size();
                            for (std::uint64_t cid : siblings) {
                                if (cid != winner) {
                                    f->scoped_children.emplace_back(fd, cid);
                                }
                            }
                        }
                    }
                    f->state = FiberState::Ready;
                    made_progress = true;
                }
            } else {
                // `sync` (1): wait until ALL children have finished
                bool all_done = true;
                for (std::uint64_t cid : f->child_ids) {
                    const Fiber* child = find_fiber(cid);
                    if (child && child->state != FiberState::Completed && child->state != FiberState::Cancelled) {
                        all_done = false;
                        break;
                    }
                }
                if (all_done) {
                    f->child_ids.clear();
                    f->state = FiberState::Ready;
                    made_progress = true;
                }
            }
        }
    }

    prune_finished_fibers();
}

std::expected<std::size_t, std::string> VM::tick(
    double dt,
    const SourceFile* source,
    DiagnosticEngine* diagnostics
) {
    if (!has_module_) {
        return std::unexpected("no compiled module loaded in VM");
    }

    active_source_ = source;
    active_diagnostics_ = diagnostics;

    struct ExecGuard {
        bool& flag;
        ~ExecGuard() { flag = false; }
    } guard{executing_};
    executing_ = true;

    try {
        for (auto& f : fibers_) {
            if (f->state == FiberState::SuspendedTimer) {
                f->wait_timer -= dt;
                if (f->wait_timer <= 0.0) {
                    f->wait_timer = 0.0;
                    f->state = FiberState::Ready;
                }
            }
        }

        drain_scheduler();
        return active_fiber_count();
    } catch (const VMRuntimeError& err) {
        fibers_.clear();
        return std::unexpected(err.what());
    }
}

std::expected<VMValue, std::string> VM::run(
    const SourceFile* source,
    DiagnosticEngine* diagnostics,
    bool invoke_main
) {
    if (!has_module_) {
        return std::unexpected("no compiled module loaded in VM");
    }

    active_source_ = source;
    active_diagnostics_ = diagnostics;
    instructions_executed_ = 0;
    fibers_.clear();

    struct ExecGuard {
        bool& flag;
        ~ExecGuard() { flag = false; }
    } guard{executing_};
    executing_ = true;

    try {
        Fiber* top = create_fiber();
        top->stack.resize(module_.top_level.local_count, VMValue{});
        top->frames.push_back(CallFrame{
            .function = &module_.top_level,
            .ip = 0,
            .stack_base = 0,
        });

        const StepOutcome outcome = step_fiber(*top, 0);
        VMValue last = top->result;
        if (outcome == StepOutcome::Finished) {
            top->state = FiberState::Completed;
        }
        drain_scheduler();

        if (invoke_main && module_.functions.contains("main")) {
            executing_ = false;
            auto main_res = call("main", {}, source, diagnostics);
            if (!main_res) {
                return main_res;
            }
            return *main_res;
        }
        return last;
    } catch (const VMRuntimeError& err) {
        fibers_.clear();
        return std::unexpected(err.what());
    }
}

std::expected<VMValue, std::string> VM::call(
    const std::string& func_name,
    const std::vector<VMValue>& args,
    const SourceFile* source,
    DiagnosticEngine* diagnostics
) {
    if (!has_module_) {
        return std::unexpected("no compiled module loaded in VM");
    }
    auto it = module_.functions.find(func_name);
    if (it == module_.functions.end()) {
        return std::unexpected(std::format("undefined function `{}`", func_name));
    }

    const CompiledFunction& fn = it->second;
    std::size_t required_params = 0;
    for (std::size_t i = 0; i < fn.param_names.size(); ++i) {
        if (i >= fn.param_defaults.size() || !fn.param_defaults[i]) {
            required_params = i + 1;
        }
    }
    if (args.size() < required_params || args.size() > fn.param_names.size()) {
        return std::unexpected(std::format(
            "function `{}` expects {} to {} argument(s), got {}",
            func_name, required_params, fn.param_names.size(), args.size()
        ));
    }

    active_source_ = source;
    active_diagnostics_ = diagnostics;

    struct ExecGuard {
        bool& flag;
        ~ExecGuard() { flag = false; }
    } guard{executing_};
    executing_ = true;

    try {
        Fiber* f = create_fiber();
        const std::uint64_t fid = f->id;

        for (std::size_t i = 0; i < args.size(); ++i) {
            VMValue arg = coerce_to_type(args[i], fn.param_types[i]);
            if (arg.is_struct()) {
                const auto* orig = static_cast<const ObjStruct*>(arg.as_obj());
                arg = VMValue{static_cast<ObjHeader*>(heap_.clone_struct(orig))};
            }
            f->stack.push_back(arg);
        }
        for (std::size_t i = args.size(); i < fn.param_names.size(); ++i) {
            VMValue def_val{};
            if (i < fn.param_defaults.size() && fn.param_defaults[i]) {
                const CompiledFunction* def_fn = fn.param_defaults[i].get();
                const std::size_t base = f->stack.size();
                if (def_fn->local_count > 0) {
                    f->stack.resize(base + def_fn->local_count, VMValue{});
                }
                f->frames.push_back(CallFrame{
                    .function = def_fn,
                    .ip = 0,
                    .stack_base = base,
                });
                (void)step_fiber(*f, 0);
                def_val = f->result;
            }
            f->stack.push_back(coerce_to_type(def_val, fn.param_types[i]));
        }
        if (fn.local_count > fn.param_names.size()) {
            f->stack.resize(fn.local_count, VMValue{});
        }
        f->frames.push_back(CallFrame{
            .function = &fn,
            .ip = 0,
            .stack_base = 0,
        });

        const StepOutcome outcome = step_fiber(*f, 0);
        VMValue result{};
        if (outcome == StepOutcome::Finished) {
            result = f->result;
            f->state = FiberState::Completed;
        }

        // Run any fibers spawned or woken during this call up to their first suspension point.
        drain_scheduler();

        // If our original fiber finished during drain, return its result.
        if (Fiber* after = find_fiber(fid); after && after->state == FiberState::Completed) {
            result = after->result;
        }
        prune_finished_fibers();
        return result;
    } catch (const VMRuntimeError& err) {
        fibers_.clear();
        return std::unexpected(err.what());
    }
}

std::expected<HotReloadReport, std::string> VM::hot_reload(
    CompiledModule new_module,
    const SourceFile* source,
    DiagnosticEngine* diagnostics
) {
    if (executing_) {
        return std::unexpected("cannot hot-reload while VM is actively stepping");
    }

    active_source_ = source;
    active_diagnostics_ = diagnostics;

    // Cancel any paused fibers referencing old bytecode pointers before swapping module_.
    fibers_.clear();

    HotReloadReport report;
    report.functions_updated = new_module.functions.size();
    report.types_updated = new_module.types.size();

    module_ = std::move(new_module);
    prepare_module();
    has_module_ = true;

    try {
        std::vector<ObjInstance*> live_instances;
        heap_.for_each_instance([&](ObjInstance& inst) {
            live_instances.push_back(&inst);
        });

        for (ObjInstance* inst : live_instances) {
            if (!inst->layout) {
                continue;
            }
            auto tit = module_.types.find(inst->layout->type_name);
            if (tit == module_.types.end()) {
                continue;
            }
            const CompiledType& updated_type = tit->second;
            const auto old_layout = inst->layout;

            std::vector<VMValue> new_vals(updated_type.fields.size());
            std::unordered_set<std::string> kept_names;

            bool schema_changed = false;
            for (std::size_t i = 0; i < updated_type.fields.size(); ++i) {
                const auto& field = updated_type.fields[i];
                kept_names.insert(field.name);

                if (auto old_idx = old_layout->find_slot(field.name)) {
                    new_vals[i] = coerce_to_type(inst->slot(*old_idx), field.type_name);
                } else {
                    VMValue def_val{};
                    if (field.default_fn) {
                        Fiber temp;
                        temp.stack.resize(field.default_fn->local_count, VMValue{});
                        temp.frames.push_back(CallFrame{
                            .function = &(*field.default_fn),
                            .ip = 0,
                            .stack_base = 0,
                        });
                        (void)step_fiber(temp, 0);
                        def_val = temp.result;
                    }
                    new_vals[i] = def_val;
                    ++report.fields_added;
                    schema_changed = true;
                }
            }

            for (const auto& old_name : old_layout->field_names) {
                if (!kept_names.contains(old_name)) {
                    ++report.fields_removed;
                    schema_changed = true;
                }
            }

            const bool order_changed = (updated_type.layout->field_names != old_layout->field_names);
            inst->init_layout(updated_type.layout.get());
            for (std::size_t i = 0; i < new_vals.size(); ++i) {
                inst->slot(i) = new_vals[i];
            }
            if (schema_changed || order_changed) {
                ++report.live_instances_migrated;
            }
        }
    } catch (const VMRuntimeError& err) {
        return std::unexpected(err.what());
    }

    return report;
}

VMValue VM::call_builtin(Fiber& fiber, BuiltinId id, std::uint8_t argc, SourceSpan span) {
    const std::size_t arg_base = fiber.stack.size() - argc;
    auto arg = [&](std::size_t i) -> const VMValue& { return fiber.stack[arg_base + i]; };

    VMValue result{};
    switch (id) {
        case BuiltinId::Print:
            for (std::uint8_t i = 0; i < argc; ++i) {
                if (i > 0) out_ << ' ';
                out_ << arg(i).to_string();
            }
            out_ << '\n';
            result = VMValue{};
            break;

        case BuiltinId::Str:
            if (argc != 1) report_error(span, "`str` expects 1 argument");
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_string(arg(0).to_string()))};
            break;

        case BuiltinId::Int:
            if (argc != 1) report_error(span, "`int` expects 1 argument");
            if (arg(0).is_int()) result = arg(0);
            else if (arg(0).is_float()) result = VMValue{static_cast<std::int64_t>(arg(0).as_float_raw())};
            else if (arg(0).is_bool()) result = VMValue{static_cast<std::int64_t>(arg(0).as_bool() ? 1 : 0)};
            else report_error(span, std::format("cannot convert `{}` to `int`", arg(0).type_name()));
            break;

        case BuiltinId::Float:
            if (argc != 1 || !arg(0).is_number()) report_error(span, "`float` expects 1 numeric argument");
            result = VMValue{arg(0).as_double()};
            break;

        case BuiltinId::Len:
            if (argc != 1) report_error(span, "`len` expects 1 argument");
            if (arg(0).is_string()) {
                result = VMValue{static_cast<std::int64_t>(
                    static_cast<const ObjString*>(arg(0).as_obj())->value.size()
                )};
            } else if (arg(0).is_list()) {
                result = VMValue{static_cast<std::int64_t>(
                    static_cast<const ObjList*>(arg(0).as_obj())->elements.size()
                )};
            } else if (arg(0).is_map()) {
                result = VMValue{static_cast<std::int64_t>(
                    static_cast<const ObjMap*>(arg(0).as_obj())->entries.size()
                )};
            } else {
                report_error(span, "`len` expects a `string`, list, or map argument");
            }
            break;

        case BuiltinId::Abs:
            if (argc != 1 || !arg(0).is_number()) report_error(span, "`abs` expects 1 numeric argument");
            if (arg(0).is_int()) result = VMValue{std::abs(arg(0).as_int())};
            else result = VMValue{std::abs(arg(0).as_float_raw())};
            break;

        case BuiltinId::Min:
        case BuiltinId::Max: {
            if (argc != 2 || !arg(0).is_number() || !arg(1).is_number()) {
                report_error(span, "`min`/`max` expects 2 numeric arguments");
            }
            const bool want_min = (id == BuiltinId::Min);
            if (arg(0).is_int() && arg(1).is_int()) {
                const auto a = arg(0).as_int();
                const auto b = arg(1).as_int();
                result = VMValue{want_min ? std::min(a, b) : std::max(a, b)};
            } else {
                const double a = arg(0).as_double();
                const double b = arg(1).as_double();
                result = VMValue{want_min ? std::min(a, b) : std::max(a, b)};
            }
            break;
        }

        case BuiltinId::Sqrt:
            result = VMValue{std::sqrt(arg(0).as_double())};
            break;
        case BuiltinId::Sin:
            result = VMValue{std::sin(arg(0).as_double())};
            break;
        case BuiltinId::Cos:
            result = VMValue{std::cos(arg(0).as_double())};
            break;
        case BuiltinId::Tan:
            result = VMValue{std::tan(arg(0).as_double())};
            break;
        case BuiltinId::Floor:
            result = VMValue{std::floor(arg(0).as_double())};
            break;
        case BuiltinId::Ceil:
            result = VMValue{std::ceil(arg(0).as_double())};
            break;
        case BuiltinId::Round:
            result = VMValue{std::round(arg(0).as_double())};
            break;
        case BuiltinId::Pow:
            result = VMValue{std::pow(arg(0).as_double(), arg(1).as_double())};
            break;
        case BuiltinId::Clamp:
            if (arg(0).is_int() && arg(1).is_int() && arg(2).is_int()) {
                result = VMValue{std::clamp(arg(0).as_int(), arg(1).as_int(), arg(2).as_int())};
            } else {
                result = VMValue{std::clamp(arg(0).as_double(), arg(1).as_double(), arg(2).as_double())};
            }
            break;
        case BuiltinId::Lerp: {
            const double a = arg(0).as_double();
            const double b = arg(1).as_double();
            const double t = arg(2).as_double();
            result = VMValue{a + (b - a) * t};
            break;
        }
        case BuiltinId::ClockMs: {
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            result = VMValue{std::chrono::duration<double, std::milli>(now).count()};
            break;
        }
        case BuiltinId::Asin:
            result = VMValue{std::asin(arg(0).as_double())};
            break;
        case BuiltinId::Acos:
            result = VMValue{std::acos(arg(0).as_double())};
            break;
        case BuiltinId::Atan2:
            result = VMValue{std::atan2(arg(0).as_double(), arg(1).as_double())};
            break;
        case BuiltinId::Sign:
            if (arg(0).is_int()) {
                const auto v = arg(0).as_int();
                result = VMValue{static_cast<std::int64_t>(v > 0 ? 1 : (v < 0 ? -1 : 0))};
            } else {
                const double v = arg(0).as_double();
                result = VMValue{v > 0.0 ? 1.0 : (v < 0.0 ? -1.0 : 0.0)};
            }
            break;
        case BuiltinId::MoveToward: {
            const double cur = arg(0).as_double();
            const double target = arg(1).as_double();
            const double max_delta = arg(2).as_double();
            const double diff = target - cur;
            if (std::abs(diff) <= max_delta) {
                result = VMValue{target};
            } else {
                result = VMValue{cur + (diff > 0.0 ? max_delta : -max_delta)};
            }
            break;
        }
        case BuiltinId::Smoothstep: {
            const double e0 = arg(0).as_double();
            const double e1 = arg(1).as_double();
            const double x = arg(2).as_double();
            if (e1 == e0) {
                result = VMValue{x < e0 ? 0.0 : 1.0};
            } else {
                const double t = std::clamp((x - e0) / (e1 - e0), 0.0, 1.0);
                result = VMValue{t * t * (3.0 - 2.0 * t)};
            }
            break;
        }
        case BuiltinId::DegToRad:
            result = VMValue{arg(0).as_double() * (3.14159265358979323846 / 180.0)};
            break;
        case BuiltinId::RadToDeg:
            result = VMValue{arg(0).as_double() * (180.0 / 3.14159265358979323846)};
            break;
        case BuiltinId::RandFloat: {
            std::uniform_real_distribution<double> dist(0.0, 1.0);
            result = VMValue{dist(nox_vm_rng())};
            break;
        }
        case BuiltinId::RandInt: {
            auto lo = arg(0).as_int();
            auto hi = arg(1).as_int();
            if (lo > hi) std::swap(lo, hi);
            std::uniform_int_distribution<std::int64_t> dist(lo, hi);
            result = VMValue{dist(nox_vm_rng())};
            break;
        }
        case BuiltinId::SeedRand:
            if (argc != 1 || !arg(0).is_int()) report_error(span, "`seed_rand` expects 1 `int` seed");
            nox_vm_rng().seed(static_cast<std::uint64_t>(arg(0).as_int()));
            result = VMValue{};
            break;
        case BuiltinId::FormatVal: {
            if (argc != 2 || !arg(1).is_string()) report_error(span, "internal format error");
            const std::string& spec = static_cast<const ObjString*>(arg(1).as_obj())->value;
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_string(format_vm_value(arg(0), spec)))};
            break;
        }
        case BuiltinId::ToJson:
            if (argc != 1) report_error(span, "`to_json` expects 1 argument");
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_string(vm_value_to_json(arg(0))))};
            break;
    }

    fiber.stack.resize(arg_base);
    return result;
}

VMValue VM::call_builtin_method(
    Fiber& fiber,
    VMValue receiver,
    const std::string& method_name,
    std::uint8_t argc,
    SourceSpan span
) {
    const std::size_t arg_base = fiber.stack.size() - argc;
    auto arg = [&](std::size_t i) -> const VMValue& { return fiber.stack[arg_base + i]; };

    VMValue result{};
    if (receiver.is_string()) {
        const std::string& s = static_cast<const ObjString*>(receiver.as_obj())->value;
        if (method_name == "contains" && argc == 1 && arg(0).is_string()) {
            const std::string& sub = static_cast<const ObjString*>(arg(0).as_obj())->value;
            result = VMValue{s.find(sub) != std::string::npos};
        } else if (method_name == "starts_with" && argc == 1 && arg(0).is_string()) {
            const std::string& pre = static_cast<const ObjString*>(arg(0).as_obj())->value;
            result = VMValue{s.starts_with(pre)};
        } else if (method_name == "ends_with" && argc == 1 && arg(0).is_string()) {
            const std::string& suf = static_cast<const ObjString*>(arg(0).as_obj())->value;
            result = VMValue{s.ends_with(suf)};
        } else if (method_name == "trim" && argc == 0) {
            std::size_t start = 0;
            while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
            std::size_t end = s.size();
            while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_string(s.substr(start, end - start)))};
        } else if (method_name == "to_upper" && argc == 0) {
            std::string out = s;
            for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_string(std::move(out)))};
        } else if (method_name == "to_lower" && argc == 0) {
            std::string out = s;
            for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_string(std::move(out)))};
        } else if (method_name == "replace" && argc == 2 && arg(0).is_string() && arg(1).is_string()) {
            const std::string& from = static_cast<const ObjString*>(arg(0).as_obj())->value;
            const std::string& to = static_cast<const ObjString*>(arg(1).as_obj())->value;
            std::string out;
            if (from.empty()) {
                out = s;
            } else {
                std::size_t pos = 0;
                while (true) {
                    const std::size_t found = s.find(from, pos);
                    if (found == std::string::npos) {
                        out.append(s, pos, s.size() - pos);
                        break;
                    }
                    out.append(s, pos, found - pos);
                    out.append(to);
                    pos = found + from.size();
                }
            }
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_string(std::move(out)))};
        } else if (method_name == "split" && argc == 1 && arg(0).is_string()) {
            const std::string& sep = static_cast<const ObjString*>(arg(0).as_obj())->value;
            std::vector<VMValue> parts;
            if (sep.empty()) {
                for (char c : s) {
                    parts.push_back(VMValue{static_cast<ObjHeader*>(heap_.alloc_string(std::string(1, c)))});
                }
            } else {
                std::size_t pos = 0;
                while (true) {
                    const std::size_t found = s.find(sep, pos);
                    if (found == std::string::npos) {
                        parts.push_back(VMValue{static_cast<ObjHeader*>(heap_.alloc_string(s.substr(pos)))});
                        break;
                    }
                    parts.push_back(VMValue{static_cast<ObjHeader*>(heap_.alloc_string(s.substr(pos, found - pos)))});
                    pos = found + sep.size();
                }
            }
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_list(std::move(parts)))};
        } else {
            report_error(span, std::format("type `string` has no method `{}`", method_name));
        }
    } else if (receiver.is_list()) {
        auto* lst = static_cast<ObjList*>(receiver.as_obj());
        if (method_name == "clear" && argc == 0) {
            if (fiber.tx_depth > 0) [[unlikely]] {
                fiber.undo_log.push_back(UndoEntry{
                    .kind = UndoKind::ListSnapshot,
                    .target = lst,
                    .list_snapshot = lst->elements,
                });
            }
            lst->elements.clear();
            result = VMValue{};
        } else if (method_name == "remove_at" && argc == 1) {
            const auto idx = arg(0).as_int();
            if (idx < 0 || static_cast<std::size_t>(idx) >= lst->elements.size()) {
                report_error(span, std::format("list index {} out of bounds (length {})", idx, lst->elements.size()));
            }
            if (fiber.tx_depth > 0) [[unlikely]] {
                fiber.undo_log.push_back(UndoEntry{
                    .kind = UndoKind::ListSnapshot,
                    .target = lst,
                    .list_snapshot = lst->elements,
                });
            }
            result = lst->elements[static_cast<std::size_t>(idx)];
            lst->elements.erase(lst->elements.begin() + static_cast<std::ptrdiff_t>(idx));
        } else if (method_name == "contains" && argc == 1) {
            const VMValue& needle = arg(0);
            bool found = false;
            for (const auto& elem : lst->elements) {
                if (vm_values_equal(elem, needle)) {
                    found = true;
                    break;
                }
            }
            result = VMValue{found};
        } else {
            report_error(span, std::format("type `List` has no method `{}`", method_name));
        }
    } else if (receiver.is_map()) {
        auto* m = static_cast<ObjMap*>(receiver.as_obj());
        if (method_name == "clear" && argc == 0) {
            if (fiber.tx_depth > 0) [[unlikely]] {
                std::vector<std::pair<VMValue, VMValue>> snap;
                snap.reserve(m->entries.size());
                m->entries.for_each([&](const VMValue& k, const VMValue& v) { snap.emplace_back(k, v); });
                fiber.undo_log.push_back(UndoEntry{
                    .kind = UndoKind::MapSnapshot,
                    .target = m,
                    .map_snapshot = std::move(snap),
                });
            }
            m->entries.clear();
            result = VMValue{};
        } else if (method_name == "keys" && argc == 0) {
            std::vector<VMValue> ks;
            ks.reserve(m->entries.size());
            m->entries.for_each([&](const VMValue& k, const VMValue&) { ks.push_back(k); });
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_list(std::move(ks)))};
        } else if (method_name == "values" && argc == 0) {
            std::vector<VMValue> vs;
            vs.reserve(m->entries.size());
            m->entries.for_each([&](const VMValue&, const VMValue& v) { vs.push_back(v); });
            result = VMValue{static_cast<ObjHeader*>(heap_.alloc_list(std::move(vs)))};
        } else {
            report_error(span, std::format("type `Map` has no method `{}`", method_name));
        }
    } else if (receiver.is_weak()) {
        const auto* w = static_cast<const ObjWeak*>(receiver.as_obj());
        if (method_name == "get" && argc == 0) {
            result = w->target ? VMValue{w->target} : VMValue::make_none();
        } else if (method_name == "is_alive" && argc == 0) {
            result = VMValue{w->target != nullptr};
        } else {
            report_error(span, std::format("type `Weak<{}>` has no method `{}`", w->target_type, method_name));
        }
    } else {
        report_error(span, std::format("type `{}` has no method `{}`", receiver.type_name(), method_name));
    }

    fiber.stack.resize(arg_base - 1);
    return result;
}

VMValue VM::construct_instance(Fiber& fiber, const CompiledType& ctype, std::uint8_t argc, SourceSpan span) {
    const std::size_t field_count = ctype.fields.size();
    if (argc > field_count) {
        report_error(span, std::format("too many arguments for `{}` constructor", ctype.name));
    }

    const std::size_t arg_base = fiber.stack.size() - argc;
    SlottedObject* obj = (ctype.kind == TypeDeclKind::Struct)
        ? static_cast<SlottedObject*>(heap_.alloc_struct(ctype.layout.get()))
        : static_cast<SlottedObject*>(heap_.alloc_instance(ctype.layout.get()));

    // Fast path: all fields supplied directly by caller (zero temporary vector allocations!)
    if (argc == field_count) {
        if (!ctype.has_float_fields) {
            for (std::size_t i = 0; i < field_count; ++i) {
                obj->slot(i) = fiber.stack[arg_base + i];
            }
        } else {
            const auto& is_flt = ctype.layout->field_is_float;
            for (std::size_t i = 0; i < field_count; ++i) {
                const VMValue& v = fiber.stack[arg_base + i];
                obj->slot(i) = (is_flt[i] && v.is_int()) ? VMValue{v.as_double()} : v;
            }
        }
        fiber.stack.resize(arg_base);
        return VMValue{static_cast<ObjHeader*>(obj)};
    }

    // General path: copy supplied arguments, then evaluate default initializers for remaining fields
    const auto& is_flt = ctype.layout->field_is_float;
    for (std::size_t i = 0; i < argc; ++i) {
        const VMValue& v = fiber.stack[arg_base + i];
        obj->slot(i) = (is_flt[i] && v.is_int()) ? VMValue{v.as_double()} : v;
    }
    fiber.stack.resize(arg_base);

    // Temporarily root `obj` on fiber stack while running default initializers so GC cannot sweep it
    fiber.stack.push_back(VMValue{static_cast<ObjHeader*>(obj)});
    for (std::size_t i = argc; i < field_count; ++i) {
        const CompiledField& f = ctype.fields[i];
        if (f.default_fn) {
            const std::size_t target_depth = fiber.frames.size();
            const std::size_t base = fiber.stack.size();
            fiber.stack.resize(base + f.default_fn->local_count, VMValue{});
            fiber.frames.push_back(CallFrame{
                .function = &(*f.default_fn),
                .ip = 0,
                .stack_base = base,
            });
            (void)step_fiber(fiber, target_depth);
            const VMValue& dv = fiber.result;
            obj->slot(i) = (is_flt[i] && dv.is_int()) ? VMValue{dv.as_double()} : dv;
        } else {
            fiber.stack.pop_back();
            report_error(span, std::format("missing required argument for field `{}.{}`", ctype.name, f.name));
        }
    }
    fiber.stack.pop_back();
    return VMValue{static_cast<ObjHeader*>(obj)};
}

std::optional<VMValue> VM::parse_json_into_type(Fiber& fiber, std::string_view json, std::string_view target_type) {
    struct Reader {
        std::string_view s;
        std::size_t pos = 0;

        void ws() noexcept {
            while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
        }
        bool consume(char c) noexcept {
            ws();
            if (pos < s.size() && s[pos] == c) { ++pos; return true; }
            return false;
        }
        bool consume_lit(std::string_view lit) noexcept {
            ws();
            if (s.substr(pos, lit.size()) == lit) { pos += lit.size(); return true; }
            return false;
        }
        std::optional<std::string> read_string() {
            ws();
            if (pos >= s.size() || s[pos] != '"') return std::nullopt;
            ++pos;
            std::string out;
            while (pos < s.size() && s[pos] != '"') {
                if (s[pos] == '\\') {
                    ++pos;
                    if (pos >= s.size()) return std::nullopt;
                    switch (s[pos++]) {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        default: return std::nullopt;
                    }
                } else {
                    out.push_back(s[pos++]);
                }
            }
            if (pos >= s.size() || s[pos] != '"') return std::nullopt;
            ++pos;
            return out;
        }
        std::optional<double> read_number(bool& is_float_out) {
            ws();
            const std::size_t start = pos;
            is_float_out = false;
            if (pos < s.size() && s[pos] == '-') ++pos;
            if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return std::nullopt;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            if (pos < s.size() && s[pos] == '.') {
                is_float_out = true;
                ++pos;
                if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return std::nullopt;
                while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            }
            if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
                is_float_out = true;
                ++pos;
                if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
                if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return std::nullopt;
                while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            }
            try {
                return std::stod(std::string(s.substr(start, pos - start)));
            } catch (...) {
                return std::nullopt;
            }
        }
        bool skip_value() {
            ws();
            if (pos >= s.size()) return false;
            if (s[pos] == '"') return read_string().has_value();
            if (s[pos] == '{') {
                ++pos;
                if (consume('}')) return true;
                do {
                    if (!read_string() || !consume(':') || !skip_value()) return false;
                } while (consume(','));
                return consume('}');
            }
            if (s[pos] == '[') {
                ++pos;
                if (consume(']')) return true;
                do {
                    if (!skip_value()) return false;
                } while (consume(','));
                return consume(']');
            }
            if (consume_lit("true") || consume_lit("false") || consume_lit("null")) return true;
            bool flt = false;
            return read_number(flt).has_value();
        }
    };

    Reader r{json, 0};

    auto parse_t = [&](auto&& self, std::string_view tname) -> std::optional<VMValue> {
        r.ws();
        if (!tname.empty() && tname.back() == '?') {
            if (r.consume_lit("null")) return VMValue::make_none();
            return self(self, tname.substr(0, tname.size() - 1));
        }
        if (tname == "int") {
            bool flt = false;
            const std::size_t saved = r.pos;
            auto num = r.read_number(flt);
            if (!num || flt) return std::nullopt;
            try {
                return VMValue{static_cast<std::int64_t>(std::stoll(std::string(r.s.substr(saved, r.pos - saved))))};
            } catch (...) {
                return std::nullopt;
            }
        }
        if (tname == "float") {
            bool flt = false;
            auto num = r.read_number(flt);
            if (!num) return std::nullopt;
            return VMValue{*num};
        }
        if (tname == "bool") {
            if (r.consume_lit("true")) return VMValue{true};
            if (r.consume_lit("false")) return VMValue{false};
            return std::nullopt;
        }
        if (tname == "string") {
            auto str = r.read_string();
            if (!str) return std::nullopt;
            return VMValue{static_cast<ObjHeader*>(heap_.alloc_string(std::move(*str)))};
        }
        if (tname.size() > 2 && tname.front() == '[' && tname.back() == ']') {
            const std::string_view elem_t = tname.substr(1, tname.size() - 2);
            if (!r.consume('[')) return std::nullopt;
            std::vector<VMValue> elems;
            if (!r.consume(']')) {
                do {
                    auto v = self(self, elem_t);
                    if (!v) return std::nullopt;
                    elems.push_back(*v);
                } while (r.consume(','));
                if (!r.consume(']')) return std::nullopt;
            }
            return VMValue{static_cast<ObjHeader*>(heap_.alloc_list(std::move(elems)))};
        }
        if (tname.starts_with("Map<") && tname.back() == '>') {
            const std::string_view inner = tname.substr(4, tname.size() - 5);
            const std::size_t comma = inner.find(',');
            if (comma == std::string_view::npos) return std::nullopt;
            std::string_view val_t = inner.substr(comma + 1);
            while (!val_t.empty() && val_t.front() == ' ') val_t.remove_prefix(1);
            if (!r.consume('{')) return std::nullopt;
            FlatVMMap map_data;
            if (!r.consume('}')) {
                do {
                    auto k = r.read_string();
                    if (!k || !r.consume(':')) return std::nullopt;
                    auto v = self(self, val_t);
                    if (!v) return std::nullopt;
                    VMValue kv{static_cast<ObjHeader*>(heap_.alloc_string(std::move(*k)))};
                    map_data.set(kv, *v);
                } while (r.consume(','));
                if (!r.consume('}')) return std::nullopt;
            }
            return VMValue{static_cast<ObjHeader*>(heap_.alloc_map(std::move(map_data)))};
        }
        if (auto tit = module_.types.find(std::string(tname)); tit != module_.types.end()) {
            const CompiledType& ctype = tit->second;
            if (!r.consume('{')) return std::nullopt;
            std::vector<VMValue> vals(ctype.fields.size());
            std::vector<bool> seen(ctype.fields.size(), false);
            if (!r.consume('}')) {
                do {
                    auto key = r.read_string();
                    if (!key || !r.consume(':')) return std::nullopt;
                    if (auto fidx = ctype.layout->find_slot(*key)) {
                        auto fv = self(self, ctype.fields[*fidx].type_name);
                        if (!fv) return std::nullopt;
                        vals[*fidx] = *fv;
                        seen[*fidx] = true;
                    } else {
                        if (!r.skip_value()) return std::nullopt;
                    }
                } while (r.consume(','));
                if (!r.consume('}')) return std::nullopt;
            }
            for (std::size_t i = 0; i < ctype.fields.size(); ++i) {
                if (seen[i]) continue;
                const auto& f = ctype.fields[i];
                if (f.default_fn) {
                    const std::size_t target_depth = fiber.frames.size();
                    const std::size_t base = fiber.stack.size();
                    fiber.stack.resize(base + f.default_fn->local_count, VMValue{});
                    fiber.frames.push_back(CallFrame{.function = &(*f.default_fn), .ip = 0, .stack_base = base});
                    (void)step_fiber(fiber, target_depth);
                    vals[i] = fiber.result;
                } else {
                    return std::nullopt;
                }
            }
            SlottedObject* obj = (ctype.kind == TypeDeclKind::Struct)
                ? static_cast<SlottedObject*>(heap_.alloc_struct(ctype.layout.get()))
                : static_cast<SlottedObject*>(heap_.alloc_instance(ctype.layout.get()));
            for (std::size_t i = 0; i < vals.size(); ++i) {
                obj->slot(i) = vals[i];
            }
            return VMValue{static_cast<ObjHeader*>(obj)};
        }
        return std::nullopt;
    };

    auto res = parse_t(parse_t, target_type);
    if (!res) return std::nullopt;
    r.ws();
    if (r.pos != r.s.size()) return std::nullopt;
    return res;
}

bool VM::has_type(const std::string& type_name) const noexcept {
    return has_module_ && module_.types.contains(type_name);
}

bool VM::has_method(const std::string& type_name, const std::string& method_name) const noexcept {
    return find_method(type_name, method_name) != nullptr;
}

const CompiledFunction* VM::find_method(
    const std::string& type_name,
    const std::string& method_name
) const noexcept {
    if (!has_module_) return nullptr;
    auto tit = module_.types.find(type_name);
    if (tit == module_.types.end()) return nullptr;
    auto mit = tit->second.methods.find(method_name);
    return mit != tit->second.methods.end() ? &mit->second : nullptr;
}

void VM::pin_instance(ObjInstance* instance) {
    if (!instance) return;
    if (std::find(pinned_instances_.begin(), pinned_instances_.end(), instance) == pinned_instances_.end()) {
        pinned_instances_.push_back(instance);
    }
}

void VM::unpin_instance(ObjInstance* instance) {
    if (!instance) return;
    pinned_instances_.erase(
        std::remove(pinned_instances_.begin(), pinned_instances_.end(), instance),
        pinned_instances_.end()
    );
}

std::expected<ObjInstance*, std::string> VM::create_instance(
    const std::string& type_name,
    const SourceFile* source,
    DiagnosticEngine* diagnostics
) {
    if (!has_module_) {
        return std::unexpected("VM has no loaded module");
    }
    auto tit = module_.types.find(type_name);
    if (tit == module_.types.end()) {
        return std::unexpected("unknown NoxLang type: " + type_name);
    }
    const CompiledType& ctype = tit->second;
    if (ctype.kind == TypeDeclKind::Struct) {
        return std::unexpected("cannot create pinned component instance of value struct: " + type_name);
    }
    active_source_ = source;
    active_diagnostics_ = diagnostics;
    try {
        Fiber temp;
        VMValue val = construct_instance(temp, ctype, 0, {});
        if (!val.is_obj() || val.as_obj()->kind != ObjKind::Instance) {
            return std::unexpected("failed constructing instance of " + type_name);
        }
        auto* inst = static_cast<ObjInstance*>(val.as_obj());
        pin_instance(inst);
        return inst;
    } catch (const VMRuntimeError& e) {
        return std::unexpected(std::string(e.what()));
    }
}

std::expected<VMValue, std::string> VM::call_method(
    ObjInstance* instance,
    const std::string& method_name,
    const std::vector<VMValue>& args,
    const SourceFile* source,
    DiagnosticEngine* diagnostics
) {
    if (!has_module_ || !instance || !instance->layout) {
        return std::unexpected("invalid instance for call_method: " + method_name);
    }
    auto tit = module_.types.find(instance->layout->type_name);
    if (tit == module_.types.end()) {
        return std::unexpected("unknown type on instance: " + instance->layout->type_name);
    }
    auto mit = tit->second.methods.find(method_name);
    if (mit == tit->second.methods.end()) {
        return std::unexpected("unknown method `" + method_name + "` on " + instance->layout->type_name);
    }
    const CompiledFunction& fn = mit->second;
    active_source_ = source;
    active_diagnostics_ = diagnostics;

    try {
        Fiber* f = create_fiber();
        f->stack.push_back(VMValue{static_cast<ObjHeader*>(instance)}); // slot 0 = self
        for (std::size_t i = 0; i < args.size(); ++i) {
            VMValue a = args[i];
            const std::size_t pidx = i + 1;
            if (pidx < fn.param_is_float.size() && fn.param_is_float[pidx] && a.is_int()) {
                a = VMValue{a.as_double()};
            }
            f->stack.push_back(a);
        }
        if (fn.local_count > f->stack.size()) {
            f->stack.resize(fn.local_count, VMValue{});
        }
        f->frames.push_back(CallFrame{
            .function = &fn,
            .ip = 0,
            .stack_base = 0,
            .is_transact = fn.transacts,
        });

        const std::uint64_t fid = f->id;
        drain_scheduler();
        VMValue ret{};
        if (Fiber* finished = find_fiber(fid); finished && finished->state == FiberState::Completed) {
            ret = finished->result;
        }
        prune_finished_fibers();
        maybe_collect_garbage();
        return ret;
    } catch (const VMRuntimeError& e) {
        return std::unexpected(std::string(e.what()));
    }
}

std::expected<VMValue, std::string> VM::call_method_fast(
    ObjInstance* instance,
    const CompiledFunction* fn,
    std::span<const VMValue> args
) {
    if (!has_module_ || !instance || !fn) {
        return std::unexpected("invalid instance or function for call_method_fast");
    }
    try {
        call_fiber_.frames.clear();
        call_fiber_.fail_handlers.clear();
        call_fiber_.defers.clear();
        call_fiber_.undo_log.clear();
        call_fiber_.scoped_children.clear();
        call_fiber_.tx_depth = 0;
        call_fiber_.state = FiberState::Ready;
        call_fiber_.result = VMValue{};

        const std::size_t need = std::max<std::size_t>(fn->local_count, args.size() + 1);
        call_fiber_.stack.resize(need);
        call_fiber_.stack[0] = VMValue{static_cast<ObjHeader*>(instance)};
        for (std::size_t i = 0; i < args.size(); ++i) {
            VMValue a = args[i];
            const std::size_t pidx = i + 1;
            if (pidx < fn->param_is_float.size() && fn->param_is_float[pidx] && a.is_int()) {
                a = VMValue{a.as_double()};
            }
            call_fiber_.stack[pidx] = a;
        }
        for (std::size_t i = args.size() + 1; i < need; ++i) {
            call_fiber_.stack[i] = VMValue{};
        }
        call_fiber_.frames.push_back(CallFrame{
            .function = fn,
            .ip = 0,
            .stack_base = 0,
            .is_transact = fn->transacts,
        });

        const std::size_t fibers_before = fibers_.size();
        (void)step_fiber(call_fiber_, 0);
        const VMValue ret = call_fiber_.result;
        call_fiber_.frames.clear();

        if (fibers_.size() > fibers_before) [[unlikely]] {
            drain_scheduler();
            prune_finished_fibers();
        }
        if (heap_.should_collect()) [[unlikely]] {
            (void)gc_step(128);
        }
        return ret;
    } catch (const VMRuntimeError& e) {
        call_fiber_.frames.clear();
        return std::unexpected(std::string(e.what()));
    }
}

} // namespace nox
