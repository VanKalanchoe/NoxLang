#include "nox/gc.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace nox {

std::string VMValue::to_string() const {
    if (is_float()) return std::format("{:g}", as_float_raw());
    if (is_int()) return std::to_string(as_int());
    if (is_bool()) return as_bool() ? "true" : "false";
    if (is_none()) return "none";
    if (is_void()) return "void";
    if (is_obj()) {
        const ObjHeader* obj = as_obj();
        if (!obj) return "void";
        switch (obj->kind) {
            case ObjKind::String:
                return static_cast<const ObjString*>(obj)->value;
            case ObjKind::Struct: {
                const auto* s = static_cast<const ObjStruct*>(obj);
                std::string out = s->layout->type_name + "(";
                for (std::size_t i = 0; i < s->slot_count; ++i) {
                    if (i > 0) out += ", ";
                    out += s->layout->field_names[i] + ": " + s->slot(i).to_string();
                }
                out += ")";
                return out;
            }
            case ObjKind::Instance: {
                const auto* inst = static_cast<const ObjInstance*>(obj);
                std::string out = inst->layout->type_name + " { ";
                for (std::size_t i = 0; i < inst->slot_count; ++i) {
                    if (i > 0) out += ", ";
                    out += inst->layout->field_names[i] + ": " + inst->slot(i).to_string();
                }
                out += " }";
                return out;
            }
            case ObjKind::List: {
                const auto* lst = static_cast<const ObjList*>(obj);
                std::string out = "[";
                for (std::size_t i = 0; i < lst->elements.size(); ++i) {
                    if (i > 0) out += ", ";
                    out += lst->elements[i].to_string();
                }
                out += "]";
                return out;
            }
            case ObjKind::Map: {
                const auto* m = static_cast<const ObjMap*>(obj);
                std::string out = "map { ";
                std::size_t idx = 0;
                m->entries.for_each([&](const VMValue& k, const VMValue& v) {
                    if (idx++ > 0) out += ", ";
                    out += k.to_string() + " => " + v.to_string();
                });
                out += " }";
                return out;
            }
            case ObjKind::Enum: {
                const auto* e = static_cast<const ObjEnum*>(obj);
                if (e->payload.empty()) return e->enum_name + "::" + e->variant_name;
                std::string out = e->enum_name + "::" + e->variant_name + "(";
                for (std::size_t i = 0; i < e->payload.size(); ++i) {
                    if (i > 0) out += ", ";
                    out += e->payload[i].to_string();
                }
                out += ")";
                return out;
            }
            case ObjKind::Closure: {
                const auto* c = static_cast<const ObjClosure*>(obj);
                return "<fn " + c->fn_name + ">";
            }
            case ObjKind::HostObject: {
                const auto* h = static_cast<const ObjHostObject*>(obj);
                return "<host " + h->type_name + ">";
            }
            case ObjKind::WeakRef: {
                const auto* w = static_cast<const ObjWeak*>(obj);
                return w->target ? ("<weak " + w->target_type + ">") : ("<weak " + w->target_type + " (expired)>");
            }
        }
    }
    return "<object>";
}

std::string_view VMValue::type_name() const noexcept {
    if (is_float()) return "float";
    if (is_int()) return "int";
    if (is_bool()) return "bool";
    if (is_none()) return "none";
    if (is_void()) return "void";
    if (is_obj()) {
        const auto* obj = as_obj();
        if (!obj) return "void";
        switch (obj->kind) {
            case ObjKind::String: return "string";
            case ObjKind::Struct: return static_cast<const ObjStruct*>(obj)->layout->type_name;
            case ObjKind::Instance: return static_cast<const ObjInstance*>(obj)->layout->type_name;
            case ObjKind::List: return "List";
            case ObjKind::Map: return "Map";
            case ObjKind::Enum: return static_cast<const ObjEnum*>(obj)->enum_name;
            case ObjKind::Closure: return "function";
            case ObjKind::HostObject: return static_cast<const ObjHostObject*>(obj)->type_name;
            case ObjKind::WeakRef: return "Weak";
        }
    }
    return "unknown";
}

bool vm_values_equal(const VMValue& a, const VMValue& b) noexcept {
    if (a.bits == b.bits) {
        if (a.is_float()) return a.as_float_raw() == b.as_float_raw(); // NaN != NaN
        return true;
    }
    if (a.is_number() && b.is_number()) {
        return a.as_double() == b.as_double();
    }
    if (a.is_obj() && b.is_obj()) {
        const auto* oa = a.as_obj();
        const auto* ob = b.as_obj();
        if (!oa || !ob || oa->kind != ob->kind) return false;
        switch (oa->kind) {
            case ObjKind::String: {
                const auto* sa = static_cast<const ObjString*>(oa);
                const auto* sb = static_cast<const ObjString*>(ob);
                return sa->hash == sb->hash && sa->value == sb->value;
            }
            case ObjKind::Struct: {
                const auto* sa = static_cast<const ObjStruct*>(oa);
                const auto* sb = static_cast<const ObjStruct*>(ob);
                if (sa->slot_count != sb->slot_count || sa->layout->type_name != sb->layout->type_name) {
                    return false;
                }
                for (std::size_t i = 0; i < sa->slot_count; ++i) {
                    if (!vm_values_equal(sa->slot(i), sb->slot(i))) return false;
                }
                return true;
            }
            case ObjKind::Enum: {
                const auto* ea = static_cast<const ObjEnum*>(oa);
                const auto* eb = static_cast<const ObjEnum*>(ob);
                if (ea->tag != eb->tag || ea->enum_name != eb->enum_name || ea->payload.size() != eb->payload.size()) {
                    return false;
                }
                for (std::size_t i = 0; i < ea->payload.size(); ++i) {
                    if (!vm_values_equal(ea->payload[i], eb->payload[i])) return false;
                }
                return true;
            }
            case ObjKind::List: {
                const auto* la = static_cast<const ObjList*>(oa);
                const auto* lb = static_cast<const ObjList*>(ob);
                if (la->elements.size() != lb->elements.size()) return false;
                for (std::size_t i = 0; i < la->elements.size(); ++i) {
                    if (!vm_values_equal(la->elements[i], lb->elements[i])) return false;
                }
                return true;
            }
            case ObjKind::WeakRef:
                return static_cast<const ObjWeak*>(oa)->target == static_cast<const ObjWeak*>(ob)->target;
            default:
                return false;
        }
    }
    return false;
}

std::size_t vm_value_hash(const VMValue& v) noexcept {
    if (v.is_obj()) {
        const auto* obj = v.as_obj();
        if (!obj) return 0;
        switch (obj->kind) {
            case ObjKind::String:
                return static_cast<const ObjString*>(obj)->hash;
            case ObjKind::Enum: {
                const auto* e = static_cast<const ObjEnum*>(obj);
                return std::hash<std::string_view>{}(e->enum_name) ^ (static_cast<std::size_t>(e->tag) * 2654435761u);
            }
            default:
                return std::hash<const void*>{}(obj);
        }
    }
    if (v.is_float()) {
        const double d = v.as_float_raw();
        return std::hash<double>{}(d == 0.0 ? 0.0 : d);
    }
    return std::hash<std::uint64_t>{}(v.bits);
}

void GCHeap::destroy_object(ObjHeader* obj) noexcept {
    switch (obj->kind) {
        case ObjKind::String:   delete static_cast<ObjString*>(obj); break;
        case ObjKind::Struct:   delete static_cast<ObjStruct*>(obj); break;
        case ObjKind::Instance: delete static_cast<ObjInstance*>(obj); break;
        case ObjKind::List:     delete static_cast<ObjList*>(obj); break;
        case ObjKind::Map:      delete static_cast<ObjMap*>(obj); break;
        case ObjKind::Enum:     delete static_cast<ObjEnum*>(obj); break;
        case ObjKind::Closure:  delete static_cast<ObjClosure*>(obj); break;
        case ObjKind::HostObject: delete static_cast<ObjHostObject*>(obj); break;
        case ObjKind::WeakRef:  delete static_cast<ObjWeak*>(obj); break;
    }
}

GCHeap::~GCHeap() {
    ObjHeader* curr = objects_;
    while (curr != nullptr) {
        ObjHeader* next = curr->next;
        destroy_object(curr);
        curr = next;
    }
    for (ObjStruct* s : struct_pool_) delete s;
    for (ObjInstance* inst : instance_pool_) delete inst;
    for (ObjList* lst : list_pool_) delete lst;
    objects_ = nullptr;
    struct_pool_.clear();
    instance_pool_.clear();
    list_pool_.clear();
    owned_layouts_.clear();
    live_objects_ = 0;
    bytes_allocated_ = 0;
}

std::size_t GCHeap::estimate_size(const ObjHeader* obj) noexcept {
    switch (obj->kind) {
        case ObjKind::String:
            return sizeof(ObjString) + static_cast<const ObjString*>(obj)->value.capacity();
        case ObjKind::Struct:
            return sizeof(ObjStruct) + static_cast<const ObjStruct*>(obj)->extra_slots.capacity() * sizeof(VMValue);
        case ObjKind::Instance:
            return sizeof(ObjInstance) + static_cast<const ObjInstance*>(obj)->extra_slots.capacity() * sizeof(VMValue);
        case ObjKind::List:
            return sizeof(ObjList) + static_cast<const ObjList*>(obj)->elements.capacity() * sizeof(VMValue);
        case ObjKind::Map:
            return sizeof(ObjMap) + static_cast<const ObjMap*>(obj)->entries.slots.size() * sizeof(FlatVMMap::Slot);
        case ObjKind::Enum:
            return sizeof(ObjEnum);
        case ObjKind::Closure:
            return sizeof(ObjClosure) + static_cast<const ObjClosure*>(obj)->captures.capacity() * sizeof(VMValue);
        case ObjKind::HostObject:
            return sizeof(ObjHostObject);
        case ObjKind::WeakRef:
            return sizeof(ObjWeak);
    }
    return sizeof(ObjHeader);
}

void GCHeap::track(ObjHeader* obj) noexcept {
    obj->next = objects_;
    objects_ = obj;
    if (phase_ == GCPhase::Marking) {
        // Allocate-black invariant during incremental marking so new objects are never prematurely swept
        obj->marked = true;
        gray_stack_.push_back(obj);
    } else if (phase_ == GCPhase::Sweeping) {
        obj->marked = false;
        if (sweep_cursor_ == &objects_) {
            sweep_cursor_ = &obj->next;
            sweep_surviving_bytes_ += estimate_size(obj);
        }
    } else {
        obj->marked = false;
    }
    ++live_objects_;
    ++total_allocations_;
    bytes_allocated_ += estimate_size(obj);
}

void GCHeap::recycle_or_delete(ObjHeader* obj) noexcept {
    if (obj->kind == ObjKind::Struct && struct_pool_.size() < kMaxPoolSize) {
        auto* s = static_cast<ObjStruct*>(obj);
        s->layout = nullptr;
        s->slot_count = 0;
        if (!s->extra_slots.empty()) s->extra_slots.clear();
        struct_pool_.push_back(s);
        return;
    }
    if (obj->kind == ObjKind::Instance && instance_pool_.size() < kMaxPoolSize) {
        auto* inst = static_cast<ObjInstance*>(obj);
        inst->layout = nullptr;
        inst->slot_count = 0;
        if (!inst->extra_slots.empty()) inst->extra_slots.clear();
        instance_pool_.push_back(inst);
        return;
    }
    if (obj->kind == ObjKind::List && list_pool_.size() < 512) {
        auto* lst = static_cast<ObjList*>(obj);
        lst->elements.clear();
        list_pool_.push_back(lst);
        return;
    }
    destroy_object(obj);
}

ObjString* GCHeap::alloc_string(std::string value) {
    auto* obj = new ObjString(std::move(value));
    track(obj);
    return obj;
}

ObjStruct* GCHeap::alloc_struct(const TypeLayout* layout) {
    ObjStruct* obj = nullptr;
    if (!struct_pool_.empty()) [[likely]] {
        obj = struct_pool_.back();
        struct_pool_.pop_back();
    } else {
        obj = new ObjStruct();
    }
    obj->init_layout(layout);
    track(obj);
    return obj;
}

ObjStruct* GCHeap::clone_struct(const ObjStruct* original) {
    ObjStruct* copy = alloc_struct(original->layout);
    const std::size_t n = original->slot_count;
    for (std::size_t i = 0; i < n; ++i) {
        const VMValue v = original->slot(i);
        if (v.is_struct()) [[unlikely]] {
            const auto* nested = static_cast<const ObjStruct*>(v.as_obj());
            copy->slot(i) = VMValue{static_cast<ObjHeader*>(clone_struct(nested))};
        } else {
            copy->slot(i) = v;
        }
    }
    return copy;
}

ObjInstance* GCHeap::alloc_instance(const TypeLayout* layout) {
    ObjInstance* obj = nullptr;
    if (!instance_pool_.empty()) [[likely]] {
        obj = instance_pool_.back();
        instance_pool_.pop_back();
    } else {
        obj = new ObjInstance();
    }
    obj->init_layout(layout);
    track(obj);
    return obj;
}

ObjInstance* GCHeap::alloc_instance(
    std::string type_name,
    std::vector<std::string> field_order,
    std::unordered_map<std::string, VMValue> fields
) {
    const TypeLayout* lay = retain_layout(TypeLayout::make(std::move(type_name), std::move(field_order)));
    auto* obj = alloc_instance(lay);
    for (const auto& [k, v] : fields) {
        obj->set_field_by_name(k, v);
    }
    return obj;
}

ObjList* GCHeap::alloc_list(std::vector<VMValue> elements) {
    ObjList* obj = nullptr;
    if (!list_pool_.empty()) [[likely]] {
        obj = list_pool_.back();
        list_pool_.pop_back();
        if (!elements.empty()) {
            obj->elements.assign(elements.begin(), elements.end());
        }
    } else {
        obj = new ObjList(std::move(elements));
    }
    track(obj);
    return obj;
}

ObjMap* GCHeap::alloc_map(FlatVMMap entries) {
    auto* obj = new ObjMap(std::move(entries));
    track(obj);
    return obj;
}

ObjEnum* GCHeap::alloc_enum(std::string enum_name, std::string variant_name, std::int32_t tag, std::vector<VMValue> payload) {
    auto* obj = new ObjEnum(std::move(enum_name), std::move(variant_name), tag, std::move(payload));
    track(obj);
    return obj;
}

ObjClosure* GCHeap::alloc_closure(const CompiledFunction* fn, std::string fn_name, std::vector<VMValue> captures) {
    auto* obj = new ObjClosure(fn, std::move(fn_name), std::move(captures));
    track(obj);
    return obj;
}

ObjHostObject* GCHeap::alloc_host_object(std::string type_name, void* native_ptr, std::uint64_t handle_id) {
    auto* obj = new ObjHostObject(std::move(type_name), native_ptr, handle_id);
    track(obj);
    return obj;
}

ObjWeak* GCHeap::alloc_weak(std::string target_type, ObjHeader* target) {
    auto* obj = new ObjWeak(std::move(target_type), target);
    track(obj);
    return obj;
}

void GCHeap::mark_object(ObjHeader* obj) {
    if (!obj || obj->marked) {
        return;
    }
    obj->marked = true;
    gray_stack_.push_back(obj);
}

void GCHeap::mark_value(const VMValue& val) {
    if (val.is_obj()) {
        mark_object(val.as_obj());
    }
}

void GCHeap::trace_black(ObjHeader* obj) {
    switch (obj->kind) {
        case ObjKind::String:
        case ObjKind::HostObject:
        case ObjKind::WeakRef:
            break;
        case ObjKind::Enum: {
            auto* e = static_cast<ObjEnum*>(obj);
            for (const auto& pv : e->payload) {
                mark_value(pv);
            }
            break;
        }
        case ObjKind::Closure: {
            auto* c = static_cast<ObjClosure*>(obj);
            for (const auto& cap : c->captures) {
                mark_value(cap);
            }
            break;
        }
        case ObjKind::Struct: {
            auto* s = static_cast<ObjStruct*>(obj);
            for (std::size_t i = 0; i < s->slot_count; ++i) {
                mark_value(s->slot(i));
            }
            break;
        }
        case ObjKind::Instance: {
            auto* inst = static_cast<ObjInstance*>(obj);
            for (std::size_t i = 0; i < inst->slot_count; ++i) {
                mark_value(inst->slot(i));
            }
            break;
        }
        case ObjKind::List: {
            auto* lst = static_cast<ObjList*>(obj);
            for (const auto& elem : lst->elements) {
                mark_value(elem);
            }
            break;
        }
        case ObjKind::Map: {
            auto* m = static_cast<ObjMap*>(obj);
            m->entries.for_each([&](const VMValue& k, const VMValue& v) {
                mark_value(k);
                mark_value(v);
            });
            break;
        }
    }
}

void GCHeap::clear_dead_weaks() noexcept {
    ObjHeader* curr = objects_;
    while (curr != nullptr) {
        if (curr->kind == ObjKind::WeakRef) {
            auto* w = static_cast<ObjWeak*>(curr);
            if (w->target && !w->target->marked) {
                w->target = nullptr;
            }
        }
        curr = curr->next;
    }
}

void GCHeap::begin_incremental_marking() noexcept {
    phase_ = GCPhase::Marking;
}

bool GCHeap::step_mark(std::size_t work_budget) {
    std::size_t steps = 0;
    while (!gray_stack_.empty() && steps < work_budget) {
        ObjHeader* obj = gray_stack_.back();
        gray_stack_.pop_back();
        trace_black(obj);
        ++steps;
    }
    return gray_stack_.empty();
}

void GCHeap::begin_incremental_sweep() {
    while (!gray_stack_.empty()) {
        ObjHeader* obj = gray_stack_.back();
        gray_stack_.pop_back();
        trace_black(obj);
    }
    clear_dead_weaks();
    phase_ = GCPhase::Sweeping;
    sweep_cursor_ = &objects_;
    sweep_freed_ = 0;
    sweep_surviving_bytes_ = 0;
}

bool GCHeap::step_sweep(std::size_t work_budget) {
    if (phase_ != GCPhase::Sweeping || !sweep_cursor_) {
        phase_ = GCPhase::Idle;
        return true;
    }
    std::size_t steps = 0;
    while (*sweep_cursor_ != nullptr && steps < work_budget) {
        ObjHeader* obj = *sweep_cursor_;
        if (!obj->marked) {
            *sweep_cursor_ = obj->next;
            recycle_or_delete(obj);
            ++sweep_freed_;
            --live_objects_;
        } else {
            obj->marked = false;
            sweep_surviving_bytes_ += estimate_size(obj);
            sweep_cursor_ = &obj->next;
        }
        ++steps;
    }
    if (*sweep_cursor_ == nullptr) {
        bytes_allocated_ = sweep_surviving_bytes_;
        next_gc_threshold_ = std::max<std::size_t>(kInitialThreshold, sweep_surviving_bytes_ * 2);
        ++total_collections_;
        total_freed_ += sweep_freed_;
        phase_ = GCPhase::Idle;
        sweep_cursor_ = nullptr;
        return true;
    }
    return false;
}

std::size_t GCHeap::finish_collection() {
    if (phase_ == GCPhase::Sweeping) {
        while (!step_sweep(1024 * 1024)) {}
        return sweep_freed_;
    }

    while (!gray_stack_.empty()) {
        ObjHeader* obj = gray_stack_.back();
        gray_stack_.pop_back();
        trace_black(obj);
    }
    clear_dead_weaks();

    std::size_t freed_this_cycle = 0;
    std::size_t surviving_bytes = 0;

    ObjHeader** curr = &objects_;
    while (*curr != nullptr) {
        ObjHeader* obj = *curr;
        if (!obj->marked) {
            *curr = obj->next;
            recycle_or_delete(obj);
            ++freed_this_cycle;
            --live_objects_;
        } else {
            obj->marked = false;
            surviving_bytes += estimate_size(obj);
            curr = &obj->next;
        }
    }

    bytes_allocated_ = surviving_bytes;
    next_gc_threshold_ = std::max<std::size_t>(kInitialThreshold, surviving_bytes * 2);
    ++total_collections_;
    total_freed_ += freed_this_cycle;
    phase_ = GCPhase::Idle;
    sweep_cursor_ = nullptr;
    return freed_this_cycle;
}

void GCHeap::for_each_instance(const std::function<void(ObjInstance&)>& visitor) {
    ObjHeader* curr = objects_;
    while (curr != nullptr) {
        if (curr->kind == ObjKind::Instance) {
            visitor(*static_cast<ObjInstance*>(curr));
        }
        curr = curr->next;
    }
}

GCStats GCHeap::stats() const noexcept {
    return GCStats{
        .live_objects = live_objects_,
        .bytes_allocated = bytes_allocated_,
        .next_gc_threshold = next_gc_threshold_,
        .total_allocations = total_allocations_,
        .total_collections = total_collections_,
        .total_freed = total_freed_,
    };
}

} // namespace nox
