#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string frame_lsp(const std::string& json) {
    return std::format("Content-Length: {}\r\n\r\n{}", json.size(), json);
}

} // namespace

TEST_CASE("NoxLang LSP v2 handles initialize, live diagnostics, hover, go-to-def, and multi-file imports", "[lsp]") {
    const auto example_path = std::filesystem::path(NOX_SOURCE_DIR) / "examples" / "modules_and_match.noxl";
    std::ifstream in_file(example_path, std::ios::binary);
    REQUIRE(in_file.good());
    std::ostringstream ss;
    ss << in_file.rdbuf();

    // Escape file text for JSON string
    std::string escaped_text;
    for (char c : ss.str()) {
        if (c == '"') escaped_text += "\\\"";
        else if (c == '\\') escaped_text += "\\\\";
        else if (c == '\n') escaped_text += "\\n";
        else if (c == '\r') {}
        else escaped_text.push_back(c);
    }
    const std::string gpath = example_path.generic_string();
    const std::string uri = (!gpath.empty() && gpath.front() == '/') ? ("file://" + gpath) : ("file:///" + gpath);

    std::string input;
    input += frame_lsp(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    input += frame_lsp(std::format(
        "{{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{{\"textDocument\":{{\"uri\":\"{}\",\"languageId\":\"noxl\",\"version\":1,\"text\":\"{}\"}}}}}}",
        uri, escaped_text
    ));
    // Hover over `Vec2` (imported from math_utils.noxl!) on 1-based line 22 (0-based line 21: `    let pos = Vec2(3.0, 4.0)`)
    input += frame_lsp(std::format(
        "{{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/hover\",\"params\":{{\"textDocument\":{{\"uri\":\"{}\"}},\"position\":{{\"line\":21,\"character\":15}}}}}}",
        uri
    ));
    // Go to Definition on `Vec2` -> should jump into math_utils.noxl!
    input += frame_lsp(std::format(
        "{{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/definition\",\"params\":{{\"textDocument\":{{\"uri\":\"{}\"}},\"position\":{{\"line\":21,\"character\":15}}}}}}",
        uri
    ));
    input += frame_lsp(R"({"jsonrpc":"2.0","id":4,"method":"shutdown","params":null})");
    input += frame_lsp(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream in(input);
    std::ostringstream out;
    nox::LspServer server(in, out);
    REQUIRE(server.run() == 0);

    const std::string output = out.str();
    REQUIRE(output.find("\"hoverProvider\":true") != std::string::npos);
    REQUIRE(output.find("\"definitionProvider\":true") != std::string::npos);
    // Multi-file import succeeded -> 0 diagnostics for modules_and_match.noxl!
    REQUIRE(output.find("\"diagnostics\":[]") != std::string::npos);
    // Hover returned `struct Vec2` from imported module!
    REQUIRE(output.find("struct Vec2") != std::string::npos);
    // Definition jumped to math_utils.noxl!
    REQUIRE(output.find("math_utils.noxl") != std::string::npos);
}
