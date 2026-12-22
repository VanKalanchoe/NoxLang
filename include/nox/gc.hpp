#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nox {

enum class ObjKind : std::uint8_t {
    String,
    Struct,
    Instance,
    List,
    Map,
    Enum,
    Closure,
    HostObject,
    WeakRef,
};

enum class GCPhase : std::uint8_t {
    Idle,
    Marking,
    Sweeping,
};

/// Non-virtual 16-byte intrusive GC header placed at the start of every heap-allocated NoxLang object.
/// Dispatched via `kind` during mark/sweep/delete (saves 8 bytes vptr per object!).
struct ObjHeader {
    ObjKind kind = ObjKind::String;
    bool marked = false;
    ObjHeader* next = nullptr;

    explicit ObjHeader(ObjKind k) noexcept : kind(k) {}
};

/// 8-byte IEEE-754 NaN-boxed runtime value (LuaJIT / SpiderMonkey style).
/// - `float` (`double`): stored directly as raw 64-bit IEEE-754 bits (zero boxing overhead!)
/// - `void`, `bool`, 48-bit signed `int`, 48-bit `ObjHeader*`: packed into quiet NaN space.
struct VMValue {
    static constexpr std::uint64_t kQNaN        = 0x7FFC000000000000ULL;
    static constexpr std::uint64_t kTagMask     = 0xFFFF000000000000ULL;
    static constexpr std::uint64_t kPayloadMask = 0x0000FFFFFFFFFFFFULL;
    static constexpr std::uint64_t kCanonNaN    = 0x7FF8000000000000ULL;

    static constexpr std::uint64_t kTagVoid     = 0x7FFC000000000000ULL;
    static constexpr std::uint64_t kTagBool     = 0x7FFD000000000000ULL;
    static constexpr std::uint64_t kTagInt      = 0x7FFE000000000000ULL;
    static constexpr std::uint64_t kTagObj      = 0xFFFC000000000000ULL;

    static constexpr std::uint64_t kValFalse    = kTagBool | 0ULL;
    static constexpr std::uint64_t kValTrue     = kTagBool | 1ULL;
    static constexpr std::uint64_t kValNone     = kTagVoid | 1ULL;

    std::uint64_t bits = kTagVoid;

    constexpr VMValue() noexcept : bits(kTagVoid) {}
    constexpr explicit VMValue(std::int64_t v) noexcept
        : bits(kTagInt | (static_cast<std::uint64_t>(v) & kPayloadMask)) {}
    explicit VMValue(double d) noexcept {
        const std::uint64_t b = std::bit_cast<std::uint64_t>(d);
        bits = ((b & kQNaN) == kQNaN) ? kCanonNaN : b;
    }
    constexpr explicit VMValue(bool b) noexcept : bits(b ? kValTrue : kValFalse) {}
    explicit VMValue(ObjHeader* ptr) noexcept
        : bits(ptr ? (kTagObj | (reinterpret_cast<std::uintptr_t>(ptr) & kPayloadMask)) : kTagVoid) {}

    [[nodiscard]] static constexpr VMValue make_int(std::int64_t v) noexcept { return VMValue{v}; }
    [[nodiscard]] static VMValue make_float(double d) noexcept { return VMValue{d}; }
    [[nodiscard]] static constexpr VMValue make_bool(bool b) noexcept { return VMValue{b}; }
    [[nodiscard]] static VMValue make_obj(ObjHeader* p) noexcept { return VMValue{p}; }
    [[nodiscard]] static constexpr VMValue make_void() noexcept { return VMValue{}; }
    [[nodiscard]] static constexpr VMValue make_none() noexcept {
        VMValue v;
        v.bits = kValNone;
        return v;
    }

    [[nodiscard]] constexpr bool is_void() const noexcept { return bits == kTagVoid; }
    [[nodiscard]] constexpr bool is_none() const noexcept { return bits == kValNone; }
    [[nodiscard]] constexpr bool is_int() const noexcept { return (bits & kTagMask) == kTagInt; }
    [[nodiscard]] constexpr bool is_float() const noexcept { return (bits & kQNaN) != kQNaN; }
    [[nodiscard]] constexpr bool is_number() const noexcept { return is_float() || is_int(); }
    [[nodiscard]] constexpr bool is_bool() const noexcept { return (bits & kTagMask) == kTagBool; }
    [[nodiscard]] constexpr bool is_obj() const noexcept { return (bits & kTagMask) == kTagObj; }

    [[nodiscard]] constexpr std::int64_t as_int() const noexcept {
        return static_cast<std::int64_t>(bits << 16) >> 16;
    }
    [[nodiscard]] double as_float_raw() const noexcept {
        return std::bit_cast<double>(bits);
    }
    [[nodiscard]] constexpr bool as_bool() const noexcept {
        return (bits & 1ULL) != 0ULL;
    }
    [[nodiscard]] ObjHeader* as_obj() const noexcept {
        return reinterpret_cast<ObjHeader*>(static_cast<std::uintptr_t>(bits & kPayloadMask));
    }

    [[nodiscard]] bool is_string() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::String;
    }
    [[nodiscard]] bool is_struct() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::Struct;
    }
    [[nodiscard]] bool is_instance() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::Instance;
    }
    [[nodiscard]] bool is_list() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::List;
    }
    [[nodiscard]] bool is_map() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::Map;
    }
    [[nodiscard]] bool is_enum() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::Enum;
    }
    [[nodiscard]] bool is_closure() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::Closure;
    }
    [[nodiscard]] bool is_host_object() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::HostObject;
    }
    [[nodiscard]] bool is_weak() const noexcept {
        return is_obj() && as_obj()->kind == ObjKind::WeakRef;
    }

    [[nodiscard]] double as_double() const noexcept {
        if (is_float()) return as_float_raw();
        if (is_int()) return static_cast<double>(as_int());
        return 0.0;
    }
    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] std::string_view type_name() const noexcept;
};

static_assert(sizeof(VMValue) == 8, "VMValue must be 8-byte NaN-boxed");

[[nodiscard]] bool vm_values_equal(const VMValue& a, const VMValue& b) noexcept;
[[nodiscard]] std::size_t vm_value_hash(const VMValue& v) noexcept;

struct VMValueHash {
    std::size_t operator()(const VMValue& v) const noexcept { return vm_value_hash(v); }
};

struct VMValueEqual {
    bool operator()(const VMValue& a, const VMValue& b) const noexcept { return vm_values_equal(a, b); }
};

/// Shared schema metadata for a NoxLang `struct`, `class`, or `component`.
/// Owned by GCHeap/CompiledModule so objects hold a raw 8-byte pointer (zero atomic refcount overhead!).
struct TypeLayout {
    std::string type_name;
    std::vector<std::string> field_names;
    std::vector<bool> field_is_float;
    std::unordered_map<std::string, std::uint32_t> field_indices;
    const void* compiled_type = nullptr; // Active CompiledType* (updated on load / hot_reload)

    [[nodiscard]] std::optional<std::uint32_t> find_slot(const std::string& name) const noexcept {
        if (auto it = field_indices.find(name); it != field_indices.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    static std::shared_ptr<TypeLayout> make(
        std::string name,
        std::vector<std::string> names,
        std::vector<bool> is_float = {},
        const void* ctype = nullptr
    ) {
        auto l = std::make_shared<TypeLayout>();
        l->type_name = std::move(name);
        l->field_names = std::move(names);
        l->field_is_float = std::move(is_float);
        l->field_is_float.resize(l->field_names.size(), false);
        l->field_indices.reserve(l->field_names.size());
        for (std::uint32_t i = 0; i < l->field_names.size(); ++i) {
            l->field_indices[l->field_names[i]] = i;
        }
        l->compiled_type = ctype;
        return l;
    }
};

struct ObjString final : ObjHeader {
    std::string value;
    std::size_t hash = 0;

    explicit ObjString(std::string v)
        : ObjHeader(ObjKind::String),
          value(std::move(v)),
          hash(std::hash<std::string_view>{}(value)) {}
};

/// Compact inline-slotted field storage: types with <= 4 fields (Vec2, Vec3, Enemy, Packet, etc.)
/// require ZERO inner heap allocations and ZERO atomic refcounts when constructed or cloned!
struct SlottedObject : ObjHeader {
    static constexpr std::size_t kInlineSlots = 4;

    const TypeLayout* layout = nullptr;
    std::uint16_t slot_count = 0;
    std::array<VMValue, kInlineSlots> inline_slots{};
    std::vector<VMValue> extra_slots;

    explicit SlottedObject(ObjKind k) noexcept : ObjHeader(k) {}

    void init_layout(const TypeLayout* lay) {
        layout = lay;
        slot_count = lay ? static_cast<std::uint16_t>(lay->field_names.size()) : 0;
        if (slot_count > kInlineSlots) [[unlikely]] {
            extra_slots.assign(slot_count - kInlineSlots, VMValue{});
        } else if (!extra_slots.empty()) [[unlikely]] {
            extra_slots.clear();
        }
    }

    [[nodiscard]] VMValue& slot(std::size_t i) noexcept {
        return (i < kInlineSlots) ? inline_slots[i] : extra_slots[i - kInlineSlots];
    }
    [[nodiscard]] const VMValue& slot(std::size_t i) const noexcept {
        return (i < kInlineSlots) ? inline_slots[i] : extra_slots[i - kInlineSlots];
    }
    [[nodiscard]] const std::string& type_name() const noexcept {
        return layout->type_name;
    }
    [[nodiscard]] std::optional<VMValue> find_field(const std::string& name) const noexcept {
        if (!layout) return std::nullopt;
        if (auto idx = layout->find_slot(name)) {
            return slot(*idx);
        }
        return std::nullopt;
    }
    bool set_field_by_name(const std::string& name, VMValue val) noexcept {
        if (!layout) return false;
        if (auto idx = layout->find_slot(name)) {
            slot(*idx) = val;
            return true;
        }
        return false;
    }
};

struct ObjStruct final : SlottedObject {
    ObjStruct() noexcept : SlottedObject(ObjKind::Struct) {}
};

struct ObjInstance final : SlottedObject {
    ObjInstance() noexcept : SlottedObject(ObjKind::Instance) {}
};

struct ObjList final : ObjHeader {
    std::vector<VMValue> elements;

    explicit ObjList(std::vector<VMValue> elems)
        : ObjHeader(ObjKind::List), elements(std::move(elems)) {}
};

/// Cache-friendly open-addressing flat hash map for VM `Map<K, V>` (zero linked-list node overhead).
struct FlatVMMap {
    struct Slot {
        VMValue key{};
        VMValue value{};
        std::size_t hash = 0;
        std::uint8_t state = 0; // 0 = Empty, 1 = Full, 2 = Tombstone
    };

    std::vector<Slot> slots;
    std::size_t count = 0;
    std::size_t used = 0; // Full + Tombstone

    [[nodiscard]] std::size_t size() const noexcept { return count; }
    [[nodiscard]] bool empty() const noexcept { return count == 0; }

    void clear() noexcept {
        for (auto& s : slots) s.state = 0;
        count = 0;
        used = 0;
    }

    void reserve(std::size_t n) {
        std::size_t need = 8;
        while (need * 2 < n * 3) need <<= 1;
        if (need > slots.size()) rehash(need);
    }

    void rehash(std::size_t new_cap) {
        std::vector<Slot> old = std::move(slots);
        slots.assign(new_cap, Slot{});
        count = 0;
        used = 0;
        const std::size_t mask = new_cap - 1;
        for (const auto& s : old) {
            if (s.state == 1) {
                std::size_t idx = s.hash & mask;
                while (slots[idx].state == 1) idx = (idx + 1) & mask;
                slots[idx] = s;
                ++count;
                ++used;
            }
        }
    }

    [[nodiscard]] static std::size_t fast_hash(const VMValue& k) noexcept {
        if (k.is_string()) [[likely]] {
            return static_cast<const ObjString*>(k.as_obj())->hash;
        }
        return vm_value_hash(k);
    }

    [[nodiscard]] static bool fast_eq(const VMValue& a, const VMValue& b) noexcept {
        if (a.bits == b.bits && !a.is_float()) [[likely]] return true;
        return vm_values_equal(a, b);
    }

    [[nodiscard]] const VMValue* find_ptr(const VMValue& key) const noexcept {
        if (count == 0) return nullptr;
        const std::size_t mask = slots.size() - 1;
        const std::size_t h = fast_hash(key);
        std::size_t idx = h & mask;
        for (;;) {
            const Slot& s = slots[idx];
            if (s.state == 0) return nullptr;
            if (s.state == 1 && s.hash == h && fast_eq(s.key, key)) [[likely]] {
                return &s.value;
            }
            idx = (idx + 1) & mask;
        }
    }

    [[nodiscard]] bool contains(const VMValue& key) const noexcept {
        return find_ptr(key) != nullptr;
    }

    void set(const VMValue& key, const VMValue& val) {
        if (slots.empty() || (used + 1) * 10 >= slots.size() * 7) [[unlikely]] {
            const std::size_t next_cap = slots.empty() ? 8 : (count * 2 < slots.size() ? slots.size() : slots.size() * 2);
            rehash(next_cap);
        }
        const std::size_t mask = slots.size() - 1;
        const std::size_t h = fast_hash(key);
        std::size_t idx = h & mask;
        std::size_t first_tomb = slots.size();
        for (;;) {
            Slot& s = slots[idx];
            if (s.state == 0) {
                const std::size_t dst = (first_tomb < slots.size()) ? first_tomb : idx;
                if (slots[dst].state == 0) ++used;
                slots[dst] = Slot{key, val, h, 1};
                ++count;
                return;
            }
            if (s.state == 2) {
                if (first_tomb == slots.size()) first_tomb = idx;
            } else if (s.hash == h && fast_eq(s.key, key)) {
                s.value = val;
                return;
            }
            idx = (idx + 1) & mask;
        }
    }

    bool erase(const VMValue& key) noexcept {
        if (count == 0) return false;
        const std::size_t mask = slots.size() - 1;
        const std::size_t h = fast_hash(key);
        std::size_t idx = h & mask;
        for (;;) {
            Slot& s = slots[idx];
            if (s.state == 0) return false;
            if (s.state == 1 && s.hash == h && fast_eq(s.key, key)) {
                s.state = 2;
                --count;
                return true;
            }
            idx = (idx + 1) & mask;
        }
    }

    template <typename Fn>
    void for_each(Fn&& fn) const {
        for (const auto& s : slots) {
            if (s.state == 1) fn(s.key, s.value);
        }
    }
};

struct ObjMap final : ObjHeader {
    FlatVMMap entries;

    ObjMap() : ObjHeader(ObjKind::Map) {}
    explicit ObjMap(FlatVMMap e)
        : ObjHeader(ObjKind::Map), entries(std::move(e)) {}
};

struct ObjEnum final : ObjHeader {
    std::string enum_name;
    std::string variant_name;
    std::int32_t tag = 0;
    std::vector<VMValue> payload;

    ObjEnum(std::string ename, std::string vname, std::int32_t t, std::vector<VMValue> data = {})
        : ObjHeader(ObjKind::Enum),
          enum_name(std::move(ename)),
          variant_name(std::move(vname)),
          tag(t),
          payload(std::move(data)) {}
};

struct CompiledFunction;

/// First-class GC-managed closure (captures outer locals by value/reference).
struct ObjClosure final : ObjHeader {
    const CompiledFunction* fn = nullptr;
    std::string fn_name;
    std::vector<VMValue> captures;

    ObjClosure(const CompiledFunction* f, std::string name, std::vector<VMValue> caps)
        : ObjHeader(ObjKind::Closure),
          fn(f),
          fn_name(std::move(name)),
          captures(std::move(caps)) {}
};

/// Engine-agnostic opaque handle wrapping a native C++ object or ECS entity ID.
struct ObjHostObject final : ObjHeader {
    std::string type_name;
    void* native_ptr = nullptr;
    std::uint64_t handle_id = 0;

    ObjHostObject(std::string tname, void* ptr, std::uint64_t id = 0)
        : ObjHeader(ObjKind::HostObject),
          type_name(std::move(tname)),
          native_ptr(ptr),
          handle_id(id) {}
};

/// Non-owning weak reference to a GC-managed class instance (`Weak<T>`).
/// Automatically cleared to `nullptr` when its target is swept by the GC.
struct ObjWeak final : ObjHeader {
    std::string target_type;
    ObjHeader* target = nullptr;

    ObjWeak(std::string tname, ObjHeader* tgt)
        : ObjHeader(ObjKind::WeakRef),
          target_type(std::move(tname)),
          target(tgt) {}
};

struct GCStats {
    std::size_t live_objects = 0;
    std::size_t bytes_allocated = 0;
    std::size_t next_gc_threshold = 0;
    std::size_t total_allocations = 0;
    std::size_t total_collections = 0;
    std::size_t total_freed = 0;
};

/// Tracing Mark-and-Sweep Garbage Collector for the NoxLang VM.
/// Uses an explicit gray worklist + free-list recycling for structs & instances.
class GCHeap {
public:
    GCHeap() = default;
    ~GCHeap();

    GCHeap(const GCHeap&) = delete;
    GCHeap& operator=(const GCHeap&) = delete;

    /// Retain a TypeLayout for the lifetime of the heap so objects can hold raw `const TypeLayout*`.
    const TypeLayout* retain_layout(std::shared_ptr<const TypeLayout> layout) {
        const TypeLayout* raw = layout.get();
        owned_layouts_.push_back(std::move(layout));
        return raw;
    }

    ObjString* alloc_string(std::string value);

    // Fast raw-layout allocators (inline fast path when pool is warm & GC is idle!)
    ObjStruct* alloc_struct(const TypeLayout* layout);
    [[nodiscard]] ObjStruct* alloc_struct_fast(const TypeLayout* layout) {
        if (phase_ == GCPhase::Idle && !struct_pool_.empty() && layout->field_names.size() <= SlottedObject::kInlineSlots) [[likely]] {
            ObjStruct* obj = struct_pool_.back();
            struct_pool_.pop_back();
            obj->layout = layout;
            obj->slot_count = static_cast<std::uint16_t>(layout->field_names.size());
            obj->marked = false;
            obj->next = objects_;
            objects_ = obj;
            ++live_objects_;
            ++total_allocations_;
            bytes_allocated_ += sizeof(ObjStruct);
            return obj;
        }
        return alloc_struct(layout);
    }
    ObjStruct* clone_struct(const ObjStruct* original);
    ObjInstance* alloc_instance(const TypeLayout* layout);
    [[nodiscard]] ObjInstance* alloc_instance_fast(const TypeLayout* layout) {
        if (phase_ == GCPhase::Idle && !instance_pool_.empty() && layout->field_names.size() <= SlottedObject::kInlineSlots) [[likely]] {
            ObjInstance* obj = instance_pool_.back();
            instance_pool_.pop_back();
            obj->layout = layout;
            obj->slot_count = static_cast<std::uint16_t>(layout->field_names.size());
            obj->marked = false;
            obj->next = objects_;
            objects_ = obj;
            ++live_objects_;
            ++total_allocations_;
            bytes_allocated_ += sizeof(ObjInstance);
            return obj;
        }
        return alloc_instance(layout);
    }

    // Convenience overload for direct C++ tests / host creation
    ObjInstance* alloc_instance(
        std::string type_name,
        std::vector<std::string> field_order,
        std::unordered_map<std::string, VMValue> fields
    );

    ObjList* alloc_list(std::vector<VMValue> elements);
    ObjMap* alloc_map(FlatVMMap entries);
    ObjEnum* alloc_enum(std::string enum_name, std::string variant_name, std::int32_t tag, std::vector<VMValue> payload = {});
    ObjClosure* alloc_closure(const CompiledFunction* fn, std::string fn_name, std::vector<VMValue> captures);
    ObjHostObject* alloc_host_object(std::string type_name, void* native_ptr, std::uint64_t handle_id = 0);
    ObjWeak* alloc_weak(std::string target_type, ObjHeader* target);

    [[nodiscard]] bool should_collect() const noexcept {
        return bytes_allocated_ >= next_gc_threshold_;
    }

    void mark_object(ObjHeader* obj);
    void mark_value(const VMValue& val);
    std::size_t finish_collection();

    // Incremental tri-color GC API (time-sliced marking & sweeping)
    [[nodiscard]] GCPhase phase() const noexcept { return phase_; }
    [[nodiscard]] bool is_marking() const noexcept { return phase_ == GCPhase::Marking; }
    void begin_incremental_marking() noexcept;
    /// Step marking up to `work_budget` gray objects. Returns true when gray stack is empty.
    bool step_mark(std::size_t work_budget);
    /// Finalize marking (call after remarking roots), clear expired Weak<T> refs, and start sweeping.
    void begin_incremental_sweep();
    /// Step sweeping up to `work_budget` objects. Returns true when sweep finishes and heap returns to Idle.
    bool step_sweep(std::size_t work_budget);

    void for_each_instance(const std::function<void(ObjInstance&)>& visitor);
    [[nodiscard]] GCStats stats() const noexcept;

private:
    static constexpr std::size_t kInitialThreshold = 4 * 1024 * 1024; // 4 MB
    static constexpr std::size_t kMaxPoolSize = 8192;

    static std::size_t estimate_size(const ObjHeader* obj) noexcept;
    static void destroy_object(ObjHeader* obj) noexcept;
    void track(ObjHeader* obj) noexcept;
    void trace_black(ObjHeader* obj);
    void clear_dead_weaks() noexcept;
    void recycle_or_delete(ObjHeader* obj) noexcept;

    ObjHeader* objects_ = nullptr;
    std::vector<ObjHeader*> gray_stack_;
    std::vector<ObjStruct*> struct_pool_;
    std::vector<ObjInstance*> instance_pool_;
    std::vector<ObjList*> list_pool_;
    std::vector<std::shared_ptr<const TypeLayout>> owned_layouts_;

    GCPhase phase_ = GCPhase::Idle;
    ObjHeader** sweep_cursor_ = nullptr;
    std::size_t sweep_freed_ = 0;
    std::size_t sweep_surviving_bytes_ = 0;

    std::size_t live_objects_ = 0;
    std::size_t bytes_allocated_ = 0;
    std::size_t next_gc_threshold_ = kInitialThreshold;
    std::size_t total_allocations_ = 0;
    std::size_t total_collections_ = 0;
    std::size_t total_freed_ = 0;
};

} // namespace nox
