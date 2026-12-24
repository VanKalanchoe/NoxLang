#pragma once

#include <iostream>
#include <optional>
#include <string>
#include <unordered_map>

namespace nox {

/// Language Server Protocol (JSON-RPC 2.0 over stdio) reusing `libnox`'s
/// Lexer, Parser, ModuleLoader, and TypeChecker for real-time IDE diagnostics,
/// multi-file imports, hover info, go-to-definition, references, cross-file rename,
/// document symbols, signature help, formatting, and type-aware dot completions.
class LspServer {
public:
    LspServer(std::istream& in = std::cin, std::ostream& out = std::cout);

    /// Run the JSON-RPC message loop until `exit` notification or EOF.
    int run();

private:
    bool read_message(std::string& payload);
    void send_message(const std::string& json_payload);

    void handle_message(const std::string& json);
    void publish_diagnostics(const std::string& uri, const std::string& text);
    std::string build_document_symbols_json(const std::string& uri);
    std::string build_completions_json(
        const std::string& uri,
        std::optional<std::size_t> line = std::nullopt,
        std::optional<std::size_t> character = std::nullopt
    );
    std::string build_hover_json(const std::string& uri, std::size_t line, std::size_t character);
    std::string build_definition_json(const std::string& uri, std::size_t line, std::size_t character);
    std::string build_references_json(const std::string& uri, std::size_t line, std::size_t character);
    std::string build_formatting_json(const std::string& uri);
    std::string build_signature_help_json(const std::string& uri, std::size_t line, std::size_t character);
    std::string build_rename_json(const std::string& uri, std::size_t line, std::size_t character, const std::string& new_name);
    std::string build_inlay_hints_json(const std::string& uri);
    std::string build_code_actions_json(const std::string& uri, std::size_t start_line, std::size_t end_line);

    std::istream& in_;
    std::ostream& out_;
    std::unordered_map<std::string, std::string> documents_;
    bool shutdown_requested_ = false;
    bool exit_requested_ = false;
};

} // namespace nox
