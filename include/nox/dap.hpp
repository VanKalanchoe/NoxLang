#pragma once

#include <iostream>
#include <string>

#include "nox/debug_session.hpp"

namespace nox {

/// Debug Adapter Protocol (DAP) server for NoxLang (`noxlang dap`).
/// Built on top of the transport-agnostic `nox::DebugSession` C++ API.
/// Supports breakpoints, conditional breakpoints, Step Over/In/Out, Pause,
/// call stack frames, Locals + Globals scopes, expandable structs/classes/lists/maps,
/// and Watch / Debug Console `evaluate` expressions.
class DapServer {
public:
    DapServer(std::istream& in = std::cin, std::ostream& out = std::cout);

    /// Run the DAP message loop until `disconnect` or EOF. Returns 0 on clean exit.
    int run();

private:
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
    DebugSession session_;
    bool terminated_ = false;
    bool disconnected_ = false;
};

} // namespace nox
