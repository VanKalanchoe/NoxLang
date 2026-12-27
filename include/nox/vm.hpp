#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "nox/bytecode.hpp"
#include "nox/gc.hpp"
#include "nox/host.hpp"
#include "nox/source.hpp"

namespace nox {

struct HotReloadReport {
    std::size_t functions_updated = 0;
    std::size_t types_updated = 0;
    std::size_t live_instances_migrated = 0;
    std::size_t fields_added = 0;
    std::size_t fields_removed = 0;
};

/// Metadata + live value for an `@export` field on a class/component instance
/// (usable by any editor inspector UI).
struct ExportedFieldInfo {
    std::string name;
    std::string type_name;
    VMValue value;
    std::optional<double> min;
    std::optional<double> max;
    std::optional<double> step;
    std::string category;
    std::unordered_map<std::string, std::string> metadata;
};

/// Generic C++ listener callback for subscribing to NoxLang `signal` emissions.
using SignalListener = std::function<void(VM&, std::span<const VMValue>)>;

/// Live local/global variable snapshot captured for debuggers (NoxEditor / DAP).
struct DebugVariable {
    std::string name;
    std::string value;
    std::string type;
    VMValue raw{};
};

/// Live call frame snapshot captured for debuggers (NoxEditor / DAP).
struct DebugFrameInfo {
    std::string function_name;
    std::size_t line = 0;
    std::size_t column = 0;
    std::vector<DebugVariable> locals;
};

/// Live pause snapshot passed to an attached `DebugHook` (e.g. `DebugSession` / `noxlang dap`).
struct DebugState {
    std::size_t line = 0;
    std::size_t column = 0;
    std::size_t frame_depth = 0;
    std::vector<DebugFrameInfo> frames;
    std::vector<DebugVariable> globals;
};

/// Return true to continue execution, false to abort the debugged program.
using DebugHook = std::function<bool(const DebugState&)>;

/// Per-function timing statistics collected when VM profiling is enabled.
struct ProfileFunctionStats {
    std::string name;
    std::uint64_t calls = 0;
    double inclusive_ms = 0.0;
    double self_ms = 0.0;
};

/// Full VM execution profile snapshot (usable by `noxlang profile` or NoxEditor's Profiler panel).
struct VMProfileReport {
    double total_ms = 0.0;
    std::uint64_t instructions = 0;
    std::uint64_t gc_runs = 0;
    double gc_total_ms = 0.0;
    std::size_t peak_fibers = 0;
    std::vector<ProfileFunctionStats> functions; // Sorted by self_ms descending
};

/// Engine-agnostic Stack Bytecode Virtual Machine for NoxLang:
/// - Tracing Mark-and-Sweep Garbage Collection (handles reference cycles)
/// - Generic C++ Host Function Bridge (`register_host` / `bind_function`)
/// - First-class `signal`s + `@export` Inspector Reflection API
/// - Verse-style `<decides>` zero-exception unwinding & `<suspends>` fiber scheduler (`tick(dt)`, `race`, `sync`, `spawn`, `await`)
/// - Deterministic instruction budget (sandbox against infinite loops)
/// - Live Hot-Reloading (swaps bytecode while preserving & migrating live heap instances)
class VM {
public:
    explicit VM(std::ostream& out = std::cout);

    /// Register native C++ functions and object types from an engine-agnostic HostRegistry.
    void register_host(const HostRegistry& host);
    void bind_function(std::string name, HostCallback callback);

    /// Wrap a native C++ pointer or ECS entity ID as a typed NoxLang host object handle.
    [[nodiscard]] VMValue make_host_object(std::string type_name, void* native_ptr, std::uint64_t handle_id = 0);

    /// Load a compiled module into the VM (replacing previous code and resetting runtime state).
    void load(CompiledModule module);

    /// Execute top-level statements, and optionally invoke `func main()` if present.
    [[nodiscard]] std::expected<VMValue, std::string> run(
        const SourceFile* source = nullptr,
        DiagnosticEngine* diagnostics = nullptr,
        bool invoke_main = true
    );

    /// Call a top-level NoxLang function by name from C++.
    /// If the function is `<suspends>` and suspends, it stays active in the fiber scheduler until `tick(dt)` finishes it.
    [[nodiscard]] std::expected<VMValue, std::string> call(
        const std::string& func_name,
        const std::vector<VMValue>& args = {},
        const SourceFile* source = nullptr,
        DiagnosticEngine* diagnostics = nullptr
    );

    /// Engine embedding API: inspect loaded module, instantiate & pin ECS script components, and invoke methods directly from C++.
    [[nodiscard]] const CompiledModule& module() const noexcept { return module_; }
    [[nodiscard]] bool has_type(const std::string& type_name) const noexcept;
    [[nodiscard]] bool has_method(const std::string& type_name, const std::string& method_name) const noexcept;
    [[nodiscard]] const CompiledFunction* find_method(
        const std::string& type_name,
        const std::string& method_name
    ) const noexcept;
    [[nodiscard]] std::expected<ObjInstance*, std::string> create_instance(
        const std::string& type_name,
        const SourceFile* source = nullptr,
        DiagnosticEngine* diagnostics = nullptr
    );
    void pin_instance(ObjInstance* instance);
    void unpin_instance(ObjInstance* instance);
    [[nodiscard]] std::expected<VMValue, std::string> call_method(
        ObjInstance* instance,
        const std::string& method_name,
        const std::vector<VMValue>& args = {},
        const SourceFile* source = nullptr,
        DiagnosticEngine* diagnostics = nullptr
    );
    /// Zero-allocation hot-path method invocation using a cached `CompiledFunction*` and persistent call fiber.
    [[nodiscard]] std::expected<VMValue, std::string> call_method_fast(
        ObjInstance* instance,
        const CompiledFunction* fn,
        std::span<const VMValue> args = {}
    );

    /// Advance simulated time by `dt` seconds and step all ready/suspended `<suspends>` fibers (`sleep`, `await`, `race`, `sync`).
    /// Returns the number of fibers still active (0 when all coroutines have completed).
    [[nodiscard]] std::expected<std::size_t, std::string> tick(
        double dt,
        const SourceFile* source = nullptr,
        DiagnosticEngine* diagnostics = nullptr
    );

    [[nodiscard]] std::size_t active_fiber_count() const noexcept;

    /// Subscribe a C++ callback to a signal on a live component/class instance.
    void on_signal(ObjInstance* instance, std::string signal_name, SignalListener listener);

    /// Emit a signal on a live instance from C++ (notifies C++ listeners & wakes awaiting NoxLang fibers).
    void emit_signal(ObjInstance* instance, const std::string& signal_name, const std::vector<VMValue>& args = {});

    /// Generic editor/inspector reflection helpers for `@export` fields and instance properties.
    [[nodiscard]] std::vector<ExportedFieldInfo> get_exported_fields(const ObjInstance* instance) const;
    [[nodiscard]] std::optional<VMValue> get_field(const ObjInstance* instance, const std::string& field_name) const;
    bool set_field(ObjInstance* instance, const std::string& field_name, VMValue value);

    /// Live Hot-Reload: swaps all function/method bytecode while preserving globals and migrating live heap instances.
    [[nodiscard]] std::expected<HotReloadReport, std::string> hot_reload(
        CompiledModule new_module,
        const SourceFile* source = nullptr,
        DiagnosticEngine* diagnostics = nullptr
    );

    [[nodiscard]] std::optional<VMValue> get_global(const std::string& name) const;
    void set_global(const std::string& name, VMValue value);

    /// Deterministic sandbox budget: 0 means unlimited.
    void set_instruction_limit(std::uint64_t max_instructions) noexcept {
        instruction_limit_ = max_instructions;
    }
    [[nodiscard]] std::uint64_t instructions_executed() const noexcept {
        return instructions_executed_;
    }

    /// Trigger an immediate Mark-and-Sweep garbage collection cycle. Returns objects freed.
    std::size_t collect_garbage();
    /// Perform one bounded incremental tri-color GC slice (`work_budget` objects marked or swept).
    /// Returns true when a full collection cycle finishes.
    bool gc_step(std::size_t work_budget = 64);
    [[nodiscard]] bool gc_in_progress() const noexcept { return heap_.phase() != GCPhase::Idle; }
    [[nodiscard]] GCStats gc_stats() const noexcept { return heap_.stats(); }
    [[nodiscard]] GCHeap& heap() noexcept { return heap_; }

    /// Attach or clear an optional line-level step-debugger hook (zero overhead when unset).
    void set_debug_hook(DebugHook hook) { debug_hook_ = std::move(hook); }
    [[nodiscard]] bool has_debug_hook() const noexcept { return static_cast<bool>(debug_hook_); }

    /// Built-in VM profiler (zero overhead when disabled).
    void set_profiling(bool enabled) noexcept { profiling_enabled_ = enabled; }
    [[nodiscard]] bool is_profiling() const noexcept { return profiling_enabled_; }
    void reset_profile();
    [[nodiscard]] VMProfileReport profile_report() const;

private:
    struct CallFrame {
        const CompiledFunction* function = nullptr;
        std::size_t ip = 0;
        std::size_t stack_base = 0;
        bool is_transact = false;
    };

    struct FailHandler {
        std::size_t frame_depth = 0;
        std::size_t stack_size = 0;
        std::size_t catch_ip = 0;
        std::size_t defer_depth = 0;
        std::size_t undo_mark = 0;
        int tx_depth = 0;
    };

    enum class UndoKind : std::uint8_t {
        SetField,
        SetGlobal,
        SetListElem,
        ListPush,
        ListSnapshot,
        MapEntry,
        MapSnapshot,
    };

    struct UndoEntry {
        UndoKind kind = UndoKind::SetField;
        ObjHeader* target = nullptr;
        std::uint32_t slot = 0;
        std::string global_name{};
        VMValue key{};
        VMValue old_val{};
        bool had_old = false;
        std::vector<VMValue> list_snapshot{};
        std::vector<std::pair<VMValue, VMValue>> map_snapshot{};
    };

    struct DeferEntry {
        std::size_t frame_depth = 0;
        std::size_t scope_depth = 0;
        const CompiledFunction* fn = nullptr;
        std::vector<VMValue> args;
    };

    enum class FiberState {
        Ready,
        SuspendedTimer,
        SuspendedSignal,
        SuspendedJoin,
        Completed,
        Cancelled,
    };

    struct Fiber {
        std::uint64_t id = 0;
        std::vector<VMValue> stack;
        std::vector<CallFrame> frames;
        std::vector<FailHandler> fail_handlers;
        std::vector<DeferEntry> defers;
        std::vector<UndoEntry> undo_log;
        std::vector<std::pair<std::size_t, std::uint64_t>> scoped_children; // (frame_depth, child_id)
        int tx_depth = 0;
        FiberState state = FiberState::Ready;

        double wait_timer = 0.0;
        ObjInstance* wait_signal_obj = nullptr;
        std::string wait_signal_name;

        std::uint8_t join_mode = 0; // 0 = Race, 1 = Sync, 2 = Rush
        std::vector<std::uint64_t> child_ids;
        VMValue result;
    };

    enum class StepOutcome {
        Finished,
        Suspended,
    };

    struct SignalSubscription {
        ObjInstance* instance = nullptr;
        std::string signal_name;
        SignalListener listener;
    };

    struct ScriptSignalSubscription {
        ObjInstance* instance = nullptr;
        std::string signal_name;
        ObjClosure* handler = nullptr;
    };

    void prepare_module();
    void mark_roots();
    void maybe_collect_garbage();

    Fiber* create_fiber();
    Fiber* find_fiber(std::uint64_t id);
    void cancel_fiber_tree(std::uint64_t id);
    void prune_finished_fibers();
    void drain_scheduler();

    template <bool Checked>
    StepOutcome step_fiber_impl(Fiber& fiber, std::size_t target_frame_depth);
    StepOutcome step_fiber(Fiber& fiber, std::size_t target_frame_depth);
    VMValue call_builtin(Fiber& fiber, BuiltinId id, std::uint8_t argc, SourceSpan span);
    VMValue call_builtin_method(
        Fiber& fiber,
        VMValue receiver,
        const std::string& method_name,
        std::uint8_t argc,
        SourceSpan span
    );
    VMValue construct_instance(Fiber& fiber, const CompiledType& ctype, std::uint8_t argc, SourceSpan span);
    std::optional<VMValue> parse_json_into_type(Fiber& fiber, std::string_view json, std::string_view target_type);
    void trigger_failure(Fiber& fiber, SourceSpan span);
    void rollback_undo_to(Fiber& fiber, std::size_t mark);
    void run_defers_for_frame(Fiber& fiber, std::size_t frame_depth, std::size_t min_scope);
    void run_defers_down_to(Fiber& fiber, std::size_t target_count);
    [[noreturn]] void report_error(SourceSpan span, std::string message, std::string hint = {});

    std::ostream& out_;
    GCHeap heap_;
    CompiledModule module_;
    bool has_module_ = false;

    std::vector<std::unique_ptr<Fiber>> fibers_;
    Fiber call_fiber_;
    std::uint64_t next_fiber_id_ = 1;
    std::unordered_map<std::string, VMValue> globals_;
    std::unordered_map<std::string, HostCallback> host_functions_;
    std::unordered_map<std::string, HostTypeBinding> host_types_;
    std::vector<SignalSubscription> signal_listeners_;
    std::vector<ScriptSignalSubscription> script_signal_listeners_;
    std::vector<ObjInstance*> pinned_instances_;

    std::uint64_t instruction_limit_ = 0;
    std::uint64_t instructions_executed_ = 0;
    bool executing_ = false;

    const SourceFile* active_source_ = nullptr;
    DiagnosticEngine* active_diagnostics_ = nullptr;
    DebugHook debug_hook_;

    bool profiling_enabled_ = false;
    double prof_total_ms_ = 0.0;
    std::uint64_t prof_gc_runs_ = 0;
    double prof_gc_total_ms_ = 0.0;
    std::size_t prof_peak_fibers_ = 0;
    std::unordered_map<std::string, ProfileFunctionStats> prof_functions_;
};

} // namespace nox
