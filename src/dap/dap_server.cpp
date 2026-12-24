#include "nox/dap.hpp"

#include <cctype>
#include <format>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>

#include "nox/compiler.hpp"
#include "nox/module_loader.hpp"
#include "nox/sema.hpp"
#include "nox/vm.hpp"

namespace nox {

namespace {

constexpr int kGlobalsScopeRef = 50000;

std::string json_escape(std::string_view s) {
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
                if (c < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                else out.push_back(static_cast<char>(c));
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::optional<std::string> extract_json_string(std::string_view json, std::string_view key, std::size_t start_pos = 0) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle, start_pos);
    if (pos == std::string_view::npos) return std::nullopt;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':' || json[pos] == '\r' || json[pos] == '\n')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"') return std::nullopt;
    ++pos;

    std::string result;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            ++pos;
            switch (json[pos]) {
                case '"': result.push_back('"'); break;
                case '\\': result.push_back('\\'); break;
                case '/': result.push_back('/'); break;
                case 'n': result.push_back('\n'); break;
                case 'r': result.push_back('\r'); break;
                case 't': result.push_back('\t'); break;
                default: result.push_back(json[pos]); break;
            }
        } else {
            result.push_back(json[pos]);
        }
        ++pos;
    }
    return result;
}

std::optional<int> extract_json_int(std::string_view json, std::string_view key, std::size_t start_pos = 0) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle, start_pos);
    if (pos == std::string_view::npos) return std::nullopt;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) ++pos;
    std::size_t end = pos;
    if (end < json.size() && json[end] == '-') ++end;
    while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end]))) ++end;
    if (end == pos || (end == pos + 1 && json[pos] == '-')) return std::nullopt;
    return std::stoi(std::string(json.substr(pos, end - pos)));
}

bool extract_json_bool(std::string_view json, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return false;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) ++pos;
    return json.substr(pos, 4) == "true";
}

/// Parses `"breakpoints": [ {"line": 10, "condition": "x > 2"}, ... ]` from a DAP `setBreakpoints` request.
std::vector<BreakpointSpec> extract_breakpoint_specs(std::string_view json) {
    std::vector<BreakpointSpec> specs;
    const std::size_t arr_key = json.find("\"breakpoints\"");
    if (arr_key == std::string_view::npos) return specs;
    const std::size_t arr_start = json.find('[', arr_key);
    if (arr_start == std::string_view::npos) return specs;

    std::size_t pos = arr_start + 1;
    while (pos < json.size()) {
        while (pos < json.size() && json[pos] != '{' && json[pos] != ']') ++pos;
        if (pos >= json.size() || json[pos] == ']') break;
        const std::size_t obj_start = pos;
        int depth = 0;
        bool in_str = false;
        while (pos < json.size()) {
            const char c = json[pos++];
            if (in_str) {
                if (c == '\\' && pos < json.size()) ++pos;
                else if (c == '"') in_str = false;
            } else {
                if (c == '"') in_str = true;
                else if (c == '{') ++depth;
                else if (c == '}') {
                    if (--depth == 0) break;
                }
            }
        }
        const std::string_view obj = json.substr(obj_start, pos - obj_start);
        if (auto line = extract_json_int(obj, "line"); line && *line > 0) {
            BreakpointSpec spec;
            spec.line = static_cast<std::size_t>(*line);
            if (auto cond = extract_json_string(obj, "condition")) {
                spec.condition = std::move(*cond);
            }
            if (auto hit = extract_json_string(obj, "hitCondition")) {
                spec.hit_condition = std::move(*hit);
            }
            if (auto log = extract_json_string(obj, "logMessage")) {
                spec.log_message = std::move(*log);
            }
            specs.push_back(std::move(spec));
        }
    }
    return specs;
}

std::string serialize_variables_json(DebugSession& session, const std::vector<DebugVariable>& vars) {
    std::string vars_json = "[";
    for (std::size_t i = 0; i < vars.size(); ++i) {
        if (i > 0) vars_json += ",";
        const int child_ref = session.register_value_ref(vars[i].raw);
        vars_json += std::format(
            "{{\"name\":{},\"value\":{},\"type\":{},\"variablesReference\":{}}}",
            json_escape(vars[i].name),
            json_escape(vars[i].value),
            json_escape(vars[i].type),
            child_ref
        );
    }
    vars_json += "]";
    return vars_json;
}

} // namespace

DapServer::DapServer(std::istream& in, std::ostream& out) : in_(in), out_(out) {}

bool DapServer::read_message(std::string& body_out) {
    std::size_t content_length = 0;
    std::string header_line;
    while (std::getline(in_, header_line)) {
        if (!header_line.empty() && header_line.back() == '\r') {
            header_line.pop_back();
        }
        if (header_line.empty()) {
            break;
        }
        constexpr std::string_view kPrefix = "Content-Length:";
        if (header_line.size() >= kPrefix.size() &&
            header_line.compare(0, kPrefix.size(), kPrefix) == 0) {
            std::string_view rest = std::string_view(header_line).substr(kPrefix.size());
            while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
            content_length = static_cast<std::size_t>(std::stoull(std::string(rest)));
        }
    }
    if (!in_ || content_length == 0) {
        return false;
    }
    body_out.assign(content_length, '\0');
    in_.read(body_out.data(), static_cast<std::streamsize>(content_length));
    return static_cast<std::size_t>(in_.gcount()) == content_length;
}

void DapServer::send_message(const std::string& json_body) {
    out_ << "Content-Length: " << json_body.size() << "\r\n\r\n" << json_body;
    out_.flush();
}

void DapServer::send_response(int request_seq, const std::string& command, bool success, const std::string& body_json) {
    const int seq = next_seq_++;
    const std::string msg = std::format(
        "{{\"seq\":{},\"type\":\"response\",\"request_seq\":{},\"success\":{},\"command\":{},\"body\":{}}}",
        seq, request_seq, success ? "true" : "false", json_escape(command), body_json
    );
    send_message(msg);
}

void DapServer::send_event(const std::string& event_name, const std::string& body_json) {
    const int seq = next_seq_++;
    const std::string msg = std::format(
        "{{\"seq\":{},\"type\":\"event\",\"event\":{},\"body\":{}}}",
        seq, json_escape(event_name), body_json
    );
    send_message(msg);
}

void DapServer::handle_set_breakpoints(int req_seq, const std::string& msg) {
    auto specs = extract_breakpoint_specs(msg);
    std::string bps_json = "[";
    for (std::size_t i = 0; i < specs.size(); ++i) {
        if (i > 0) bps_json += ",";
        bps_json += std::format("{{\"verified\":true,\"line\":{}}}", specs[i].line);
    }
    bps_json += "]";
    session_.set_breakpoints(std::move(specs));
    send_response(req_seq, "setBreakpoints", true, std::format("{{\"breakpoints\":{}}}", bps_json));
}

void DapServer::run_program() {
    DiagnosticEngine diag;
    ModuleLoader loader;
    auto loaded = loader.load(program_path_, diag);
    if (!loaded) {
        send_event("output", std::format("{{\"category\":\"stderr\",\"output\":{}}}", json_escape(loaded.error() + "\n")));
        send_event("terminated");
        terminated_ = true;
        return;
    }

    TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        send_event("output", std::format("{{\"category\":\"stderr\",\"output\":{}}}", json_escape(diag.format_all(loaded->entry_source()))));
        send_event("terminated");
        terminated_ = true;
        return;
    }

    BytecodeCompiler compiler;
    auto mod = compiler.compile(loaded->entry_source(), loaded->program, diag);
    if (!mod) {
        send_event("output", std::format("{{\"category\":\"stderr\",\"output\":{}}}", json_escape(diag.format_all(loaded->entry_source()))));
        send_event("terminated");
        terminated_ = true;
        return;
    }

    std::ostringstream script_out;
    VM vm(script_out);
    vm.load(std::move(*mod));

    if (stop_on_entry_) session_.step_in();
    else session_.continue_exec();

    session_.set_log_handler([&](std::size_t, const std::string& log_line) {
        send_event("output", std::format("{{\"category\":\"console\",\"output\":{}}}", json_escape(log_line + "\n")));
    });

    session_.attach(vm, [&](DebugSession& sess, const DebugState& state, std::string_view reason) {
        // Flush any script output produced so far
        if (std::string pending = script_out.str(); !pending.empty()) {
            script_out.str("");
            script_out.clear();
            send_event("output", std::format("{{\"category\":\"stdout\",\"output\":{}}}", json_escape(pending)));
        }

        send_event("stopped", std::format("{{\"reason\":{},\"threadId\":1,\"allThreadsStopped\":true}}", json_escape(reason)));

        // Paused command loop: inspect stack/locals/globals/children, evaluate watches, or step/continue/disconnect
        std::string msg;
        while (read_message(msg)) {
            const int req_seq = extract_json_int(msg, "seq").value_or(0);
            const std::string cmd = extract_json_string(msg, "command").value_or("");

            if (cmd == "threads") {
                send_response(req_seq, cmd, true, "{\"threads\":[{\"id\":1,\"name\":\"main\"}]}");
            } else if (cmd == "stackTrace") {
                std::string frames_json = "[";
                for (std::size_t i = 0; i < state.frames.size(); ++i) {
                    if (i > 0) frames_json += ",";
                    const auto& f = state.frames[i];
                    frames_json += std::format(
                        "{{\"id\":{},\"name\":{},\"source\":{{\"path\":{}}},\"line\":{},\"column\":{}}}",
                        i + 1,
                        json_escape(f.function_name),
                        json_escape(program_path_),
                        f.line,
                        f.column
                    );
                }
                frames_json += "]";
                send_response(req_seq, cmd, true, std::format("{{\"stackFrames\":{},\"totalFrames\":{}}}", frames_json, state.frames.size()));
            } else if (cmd == "scopes") {
                const int fid = extract_json_int(msg, "frameId").value_or(1);
                send_response(
                    req_seq,
                    cmd,
                    true,
                    std::format(
                        "{{\"scopes\":["
                        "{{\"name\":\"Locals\",\"variablesReference\":{},\"expensive\":false}},"
                        "{{\"name\":\"Globals\",\"variablesReference\":{},\"expensive\":false}}"
                        "]}}",
                        fid, kGlobalsScopeRef
                    )
                );
            } else if (cmd == "variables") {
                const int vref = extract_json_int(msg, "variablesReference").value_or(1);
                std::string vars_json = "[]";
                if (vref == kGlobalsScopeRef) {
                    vars_json = serialize_variables_json(sess, state.globals);
                } else if (vref >= 1 && static_cast<std::size_t>(vref) <= state.frames.size()) {
                    vars_json = serialize_variables_json(sess, state.frames[static_cast<std::size_t>(vref - 1)].locals);
                } else if (vref > kGlobalsScopeRef) {
                    vars_json = serialize_variables_json(sess, sess.children_for_ref(vref));
                }
                send_response(req_seq, cmd, true, std::format("{{\"variables\":{}}}", vars_json));
            } else if (cmd == "evaluate") {
                const std::string expr = extract_json_string(msg, "expression").value_or("");
                const int fid = extract_json_int(msg, "frameId").value_or(1);
                const std::size_t frame_idx = (fid >= 1) ? static_cast<std::size_t>(fid - 1) : 0;
                auto res = sess.evaluate(expr, frame_idx);
                if (res) {
                    const int child_ref = sess.register_value_ref(res->raw);
                    send_response(
                        req_seq,
                        cmd,
                        true,
                        std::format(
                            "{{\"result\":{},\"type\":{},\"variablesReference\":{}}}",
                            json_escape(res->value),
                            json_escape(res->type),
                            child_ref
                        )
                    );
                } else {
                    send_response(req_seq, cmd, false, std::format("{{\"message\":{}}}", json_escape(res.error())));
                }
            } else if (cmd == "setBreakpoints") {
                handle_set_breakpoints(req_seq, msg);
            } else if (cmd == "continue") {
                sess.continue_exec();
                send_response(req_seq, cmd, true, "{\"allThreadsContinued\":true}");
                return;
            } else if (cmd == "next") {
                sess.step_over();
                send_response(req_seq, cmd, true);
                return;
            } else if (cmd == "stepIn") {
                sess.step_in();
                send_response(req_seq, cmd, true);
                return;
            } else if (cmd == "stepOut") {
                sess.step_out();
                send_response(req_seq, cmd, true);
                return;
            } else if (cmd == "disconnect" || cmd == "terminate") {
                disconnected_ = true;
                sess.abort();
                send_response(req_seq, cmd, true);
                return;
            } else {
                send_response(req_seq, cmd, true);
            }
        }
        disconnected_ = true;
        sess.abort();
    });

    auto res = vm.run(&loaded->entry_source(), &diag, /*invoke_main=*/true);
    if (!res && !disconnected_) {
        send_event("output", std::format("{{\"category\":\"stderr\",\"output\":{}}}", json_escape(res.error() + "\n")));
    }

    int safety_ticks = 0;
    while (!disconnected_ && vm.active_fiber_count() > 0 && safety_ticks++ < 10000) {
        auto tr = vm.tick(0.1, &loaded->entry_source(), &diag);
        if (!tr) break;
    }

    if (std::string remaining = script_out.str(); !remaining.empty()) {
        send_event("output", std::format("{{\"category\":\"stdout\",\"output\":{}}}", json_escape(remaining)));
    }
    if (!disconnected_) {
        send_event("terminated");
    }
    terminated_ = true;
}

int DapServer::run() {
    std::string msg;
    while (!disconnected_ && read_message(msg)) {
        const int req_seq = extract_json_int(msg, "seq").value_or(0);
        const std::string cmd = extract_json_string(msg, "command").value_or("");

        if (cmd == "initialize") {
            send_response(
                req_seq,
                cmd,
                true,
                "{\"supportsConfigurationDoneRequest\":true,"
                "\"supportsConditionalBreakpoints\":true,"
                "\"supportsHitConditionalBreakpoints\":true,"
                "\"supportsLogPoints\":true,"
                "\"supportsEvaluateForHovers\":true,"
                "\"supportsStepBack\":false,"
                "\"supportsRestartRequest\":false}"
            );
            send_event("initialized");
        } else if (cmd == "launch") {
            program_path_ = extract_json_string(msg, "program").value_or("");
            stop_on_entry_ = extract_json_bool(msg, "stopOnEntry");
            if (program_path_.empty()) {
                send_response(req_seq, cmd, false, "{\"message\":\"missing `program` path in launch configuration\"}");
            } else {
                send_response(req_seq, cmd, true);
            }
        } else if (cmd == "setBreakpoints") {
            handle_set_breakpoints(req_seq, msg);
        } else if (cmd == "configurationDone") {
            send_response(req_seq, cmd, true);
            if (!program_path_.empty() && !terminated_) {
                run_program();
            }
        } else if (cmd == "threads") {
            send_response(req_seq, cmd, true, "{\"threads\":[{\"id\":1,\"name\":\"main\"}]}");
        } else if (cmd == "disconnect" || cmd == "terminate") {
            disconnected_ = true;
            send_response(req_seq, cmd, true);
            break;
        } else {
            send_response(req_seq, cmd, true);
        }
    }
    return 0;
}

} // namespace nox
