#pragma once

#include <iostream>
#include <string>
#include <unordered_set>

namespace nox {

/// Debug Adapter Protocol (DAP) server for NoxLang (`noxlang dap`).
/// Runs over stdio using standard `Content-Length` JSON framing so VS Code
/// (and any DAP client) can set breakpoints, step line-by-line, inspect
/// call stacks, and view live local variables in `.noxl` scripts.
class DapServer {
public:
    DapServer(std::istream& in = std::cin, std::ostream& out = std::cout);

    /// Run the DAP message loop until `disconnect` or EOF. Returns 0 on clean exit.
    int run();

private:
    enum class RunMode {
        Continue,
        StepIn,
        StepOver,
    };

    bool read_message(std::string& body_out);
    void send_message(const std::string& json_body);
    void send_response(int request_seq, const std::string& command, bool success, const std::string& body_json = "{}");
    void send_event(const std::string& event_name, const std::string& body_json = "{}");

    void handle_set_breakpoints(int req_seq, const std::string& msg);
    void run_program();

    std::istream& in_;
    std::ostream& out_;
    int next_seq_ = 1;
    std::string program_path_;
    bool stop_on_entry_ = false;
    std::unordered_set<std::size_t> breakpoints_;
    RunMode mode_ = RunMode::Continue;
    std::size_t step_target_depth_ = 0;
    bool terminated_ = false;
    bool disconnected_ = false;
};

} // namespace nox
