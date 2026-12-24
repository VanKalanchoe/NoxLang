#pragma once

#include <cstddef>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "nox/vm.hpp"

namespace nox {

enum class DebugRunMode {
    Continue,
    StepIn,
    StepOver,
    StepOut,
};

struct BreakpointSpec {
    std::size_t line = 0;
    std::string condition;     // Optional NoxLang boolean expression, e.g. `hp < 50 && alive`
    std::string hit_condition; // Optional hit count expression, e.g. `3`, `>= 5`, `% 10`
    std::string log_message;   // Optional logpoint message with `{expr}` interpolation (logs without pausing!)
};

struct DebugEvalResult {
    std::string value;
    std::string type;
    VMValue raw{};
};

/// Returns true if `value` has expandable child fields/elements (struct, class/component, list, map, tagged enum, weak ref).
[[nodiscard]] bool is_expandable_debug_value(const VMValue& value) noexcept;

/// Returns child variables for structs, classes/components, lists, maps, tagged enums, and weak references.
[[nodiscard]] std::vector<DebugVariable> inspect_debug_children(const VMValue& value, std::size_t max_items = 256);

/// Transport-agnostic C++ Debugger Session for NoxLang.
/// Designed to be driven directly in-process by an engine editor (e.g. NoxEditor / NoxUI)
/// OR wrapped by the standard DAP server (`noxlang dap`) for VS Code, Rider, Zed, Neovim, etc.
class DebugSession {
public:
    /// Called whenever execution pauses (breakpoint, conditional breakpoint, step, or pause request).
    /// Inside this callback, call `continue_exec()`, `step_in()`, `step_over()`, `step_out()`, or `abort()`,
    /// and inspect `frames()`, `expand_value()`, or `evaluate()`.
    using PauseHandler = std::function<void(DebugSession&, const DebugState&, std::string_view reason)>;

    /// Called whenever a logpoint fires (without pausing execution).
    using LogHandler = std::function<void(std::size_t line, const std::string& message)>;

    /// Configure breakpoints (replaces any existing breakpoints).
    void set_breakpoints(std::vector<BreakpointSpec> specs);
    void set_breakpoint(
        std::size_t line,
        std::string condition = {},
        std::string hit_condition = {},
        std::string log_message = {}
    );
    void set_log_handler(LogHandler handler) { log_handler_ = std::move(handler); }
    void remove_breakpoint(std::size_t line);
    void clear_breakpoints();
    [[nodiscard]] bool has_breakpoint(std::size_t line) const;

    /// Execution control (call before run or inside `PauseHandler`).
    void continue_exec() noexcept;
    void step_in() noexcept;
    void step_over() noexcept;
    void step_out() noexcept;
    void request_pause() noexcept;
    void abort() noexcept;

    [[nodiscard]] DebugRunMode run_mode() const noexcept { return mode_; }
    [[nodiscard]] bool is_aborted() const noexcept { return aborted_; }

    /// Attach this session to a VM. Replaces any prior `vm.set_debug_hook(...)`.
    void attach(VM& vm, PauseHandler on_pause);

    /// Read-only inspection of the currently paused snapshot (valid inside `PauseHandler`).
    [[nodiscard]] const DebugState* current_state() const noexcept { return current_state_; }

    /// Pure, side-effect-free watch / conditional-breakpoint expression evaluator.
    /// Evaluates expressions like `hp < 50`, `hero.hp + 10`, `scores[2]`, `len(scores)`, `hero.name == "Aria"`.
    [[nodiscard]] std::expected<DebugEvalResult, std::string> evaluate(
        std::string_view expr,
        std::size_t frame_index = 0
    ) const;

    /// Reference-ID helpers for tree views (NoxEditor UI or DAP `variablesReference`).
    /// Reset automatically at the start of every pause.
    int register_value_ref(const VMValue& val);
    [[nodiscard]] std::vector<DebugVariable> children_for_ref(int ref) const;

private:
    bool evaluate_condition(std::string_view condition, const DebugState& state) const;
    bool matches_hit_condition(std::string_view hit_cond, std::size_t hit_count) const noexcept;
    std::string format_log_message(std::string_view tmpl, const DebugState& state) const;
    bool on_vm_step(const DebugState& state);

    struct BreakpointEntry {
        std::string condition;
        std::string hit_condition;
        std::string log_message;
        std::size_t hits = 0;
    };

    std::unordered_map<std::size_t, BreakpointEntry> breakpoints_; // line -> entry
    DebugRunMode mode_ = DebugRunMode::Continue;
    std::size_t step_target_depth_ = 0;
    bool pause_requested_ = false;
    bool aborted_ = false;
    PauseHandler pause_handler_;
    LogHandler log_handler_;

    const DebugState* current_state_ = nullptr;
    std::vector<VMValue> expanded_refs_; // 1-indexed via kNestedRefBase + i
};

} // namespace nox
