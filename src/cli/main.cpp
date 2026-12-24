#include "nox/nox.hpp"

#include <chrono>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {

std::expected<std::string, std::string> read_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::unexpected(std::format("could not open file `{}`", path));
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

void print_help() {
    std::cout
        << std::format("NoxLang CLI v{}\n", nox::kVersion)
        << "Usage:\n"
        << "  noxlang run <file.noxl|file.noxc>    Run a .noxl script or precompiled .noxc bytecode cache\n"
        << "  noxlang compile-bc <file> [-o out]   Precompile a .noxl script into a binary .noxc bytecode cache\n"
        << "  noxlang build <file.noxl> [--debug] [-o out]  Compile to a native executable (C++23 -O3, or -g with --debug)\n"
        << "  noxlang bench <file.noxl>            Benchmark Bytecode VM vs. Native -O2 binary\n"
        << "  noxlang profile <file.noxl>          Profile hot functions, GC pauses, and fibers on the VM\n"
        << "  noxlang new <project_name>           Scaffold a new NoxLang project (noxlang.toml)\n"
        << "  noxlang test [dir]                   Discover and run *_test.noxl scripts\n"
        << "  noxlang emit-cpp <file.noxl>         Print generated C++23 code for a .noxl file\n"
        << "  noxlang check <file.noxl>            Type-check a .noxl file (and imports) without running\n"
        << "  noxlang fmt <file.noxl> [--check|--stdout]  Format a .noxl file in place (or check/stdout)\n"
        << "  noxlang disasm <file.noxl>           Print the VM bytecode disassembly\n"
        << "  noxlang lsp                          Run the Language Server Protocol (stdio) for VS Code\n"
        << "  noxlang dap                          Run the Debug Adapter Protocol (stdio) step-debugger for VS Code\n"
        << "  noxlang repl                         Start the interactive NoxLang REPL\n"
        << "  noxlang ast <file.noxl>              Print the parsed AST\n"
        << "  noxlang tokens <file.noxl>           Display lexer tokens\n"
        << "  noxlang <file.noxl>                  Shortcut for `noxlang run <file.noxl>`\n"
        << "  noxlang --version / --help           Version and help\n";
}

int dump_tokens(const nox::SourceFile& source) {
    nox::DiagnosticEngine diagnostics;
    nox::Lexer lexer(source, diagnostics);
    const auto tokens = lexer.tokenize();

    for (const auto& tok : tokens) {
        const auto loc = source.locate(tok.span.start);
        std::cout << std::format(
            "{:>4}:{:<3}  {:<15}  {}\n",
            loc.line, loc.column, nox::token_kind_name(tok.kind), tok.lexeme
        );
    }

    if (diagnostics.has_errors()) {
        std::cerr << "\n" << diagnostics.format_all(source);
        return 1;
    }
    return 0;
}

int dump_ast_file(const std::string& path) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }
    std::cout << nox::dump_ast(loaded->program);
    return 0;
}

int check_file(const std::string& path) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }

    nox::TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    if (!diag.diagnostics().empty()) {
        std::cerr << diag.format_all(loaded->entry_source());
    }
    std::cout << std::format("ok: `{}` passed type checking with 0 errors ({} warnings)\n", path, diag.diagnostics().size());
    return 0;
}

int profile_file(const std::string& path) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }

    nox::TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(loaded->entry_source(), loaded->program, diag);
    if (!mod) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    std::ostringstream script_out;
    nox::VM vm(script_out);
    vm.set_profiling(true);
    vm.load(std::move(*mod));

    auto res = vm.run(&loaded->entry_source(), &diag, /*invoke_main=*/true);
    if (!res) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }
    int safety_ticks = 0;
    while (vm.active_fiber_count() > 0 && safety_ticks++ < 10000) {
        auto tr = vm.tick(0.1, &loaded->entry_source(), &diag);
        if (!tr) {
            std::cerr << diag.format_all(loaded->entry_source());
            return 1;
        }
    }

    const nox::VMProfileReport rep = vm.profile_report();
    std::cout << std::format("Profile: {}\n", path);
    std::cout << std::format(
        "  Total: {:.3f} ms | Instructions: {} | GC: {} runs ({:.3f} ms) | Peak Fibers: {}\n\n",
        rep.total_ms, rep.instructions, rep.gc_runs, rep.gc_total_ms, rep.peak_fibers
    );
    std::cout << std::format("  {:<28} {:>10} {:>12} {:>12} {:>8}\n", "Function", "Calls", "Self (ms)", "Incl (ms)", "% Total");
    std::cout << "  " << std::string(74, '-') << "\n";
    for (const auto& fn : rep.functions) {
        const double pct = rep.total_ms > 0.0001 ? (fn.self_ms / rep.total_ms) * 100.0 : 0.0;
        std::cout << std::format(
            "  {:<28} {:>10} {:>12.3f} {:>12.3f} {:>7.1f}%\n",
            fn.name, fn.calls, fn.self_ms, fn.inclusive_ms, pct
        );
    }
    return 0;
}

int format_file(const std::string& path, bool check_only, bool to_stdout) {
    auto content = read_file(path);
    if (!content) {
        std::cerr << "error: " << content.error() << "\n";
        return 1;
    }

    const std::string formatted = nox::format_source(*content);
    if (to_stdout) {
        std::cout << formatted;
        return 0;
    }
    if (check_only) {
        if (formatted != *content) {
            std::cerr << std::format("needs formatting: `{}`\n", path);
            return 1;
        }
        std::cout << std::format("ok: `{}` is properly formatted\n", path);
        return 0;
    }
    if (formatted != *content) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            std::cerr << std::format("error: could not write `{}`\n", path);
            return 1;
        }
        out << formatted;
    }
    std::cout << std::format("formatted `{}`\n", path);
    return 0;
}

int disasm_file(const std::string& path) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }

    nox::TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(loaded->entry_source(), loaded->program, diag);
    if (!mod) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    std::cout << nox::disassemble_module(*mod);
    return 0;
}

int emit_cpp_file(const std::string& path) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }

    nox::TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    nox::CppCodegen codegen;
    auto cpp = codegen.generate(loaded->program, diag, &loaded->entry_source());
    if (!cpp) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    std::cout << *cpp;
    return 0;
}

int build_native_file(const std::string& path, const std::string& output_path, bool debug_symbols = false) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }

    nox::TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    nox::CppCodegen codegen;
    auto cpp = codegen.generate(loaded->program, diag, &loaded->entry_source());
    if (!cpp) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    std::filesystem::path out_exe = output_path.empty()
        ? std::filesystem::path(path).replace_extension(".exe")
        : std::filesystem::path(output_path);

    if (out_exe.has_parent_path()) {
        std::filesystem::create_directories(out_exe.parent_path());
    }

    const std::filesystem::path tmp_cpp =
        std::filesystem::temp_directory_path() / (out_exe.stem().string() + "_nox_generated.cpp");

    {
        std::ofstream f(tmp_cpp, std::ios::binary);
        if (!f) {
            std::cerr << std::format("error: could not write generated C++ file `{}`\n", tmp_cpp.string());
            return 1;
        }
        f << *cpp;
    }

    const std::string flags = debug_symbols ? "-std=c++23 -g -O0" : "-std=c++23 -O3 -fno-math-errno -march=native";
    const std::string cmd = std::format(
        "g++ {} \"{}\" -o \"{}\"",
        flags, tmp_cpp.string(), out_exe.string()
    );
    const int rc = std::system(cmd.c_str());
    if (rc != 0) {
        std::cerr << "error: native C++23 compiler failed (make sure `g++` is on PATH)\n";
        return 1;
    }

    std::cout << std::format("built native binary: {}\n", out_exe.string());
    return 0;
}

int bench_file(const std::string& path) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }

    nox::TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    // 1. Compile & time Bytecode VM
    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(loaded->entry_source(), loaded->program, diag);
    if (!mod) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    std::ostringstream vm_out;
    nox::VM vm(vm_out);
    vm.load(std::move(*mod));

    const auto vm_t0 = std::chrono::steady_clock::now();
    auto vm_res = vm.run(&loaded->entry_source(), &diag, /*invoke_main=*/true);
    const auto vm_t1 = std::chrono::steady_clock::now();
    if (!vm_res) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }
    const double vm_ms = std::chrono::duration<double, std::milli>(vm_t1 - vm_t0).count();

    // 2. Compile & time Native C++23 -O2 binary
    nox::CppCodegen codegen;
    auto cpp = codegen.generate(loaded->program, diag);
    if (!cpp) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_bench";
    std::filesystem::create_directories(tmp_dir);
    const auto cpp_p = tmp_dir / "bench.cpp";
    const auto exe_p = tmp_dir / "bench.exe";
    const auto out_p = tmp_dir / "bench.out.txt";
    { std::ofstream f(cpp_p, std::ios::binary); f << *cpp; }

    const int build_rc = std::system(
        std::format("g++ -std=c++23 -O2 \"{}\" -o \"{}\"", cpp_p.string(), exe_p.string()).c_str()
    );
    if (build_rc != 0) {
        std::cerr << "error: native benchmark compilation failed\n";
        return 1;
    }

#ifdef _WIN32
    const std::string run_cmd = std::format("cmd /c \"\"{}\" > \"{}\"\"", exe_p.string(), out_p.string());
#else
    const std::string run_cmd = std::format("\"{}\" > \"{}\"", exe_p.string(), out_p.string());
#endif

    const auto nat_t0 = std::chrono::steady_clock::now();
    const int run_rc = std::system(run_cmd.c_str());
    const auto nat_t1 = std::chrono::steady_clock::now();
    if (run_rc != 0) {
        std::cerr << "error: native benchmark binary failed\n";
        return 1;
    }
    const double nat_ms = std::chrono::duration<double, std::milli>(nat_t1 - nat_t0).count();

    std::cout << std::format("Benchmark: {}\n", path);
    std::cout << std::format("  Output:      {}", vm_out.str());
    std::cout << std::format("  Bytecode VM: {:.2f} ms ({} instructions)\n", vm_ms, vm.instructions_executed());
    std::cout << std::format("  Native -O2:  {:.2f} ms (includes process launch)\n", nat_ms);
    if (nat_ms > 0.001) {
        std::cout << std::format("  Speedup:     {:.1f}x\n", vm_ms / nat_ms);
    }
    return 0;
}

int scaffold_new_project(const std::string& project_name) {
    const std::filesystem::path root(project_name);
    if (std::filesystem::exists(root)) {
        std::cerr << std::format("error: directory `{}` already exists\n", project_name);
        return 1;
    }

    std::filesystem::create_directories(root / "src");
    std::filesystem::create_directories(root / "tests");

    {
        std::ofstream toml(root / "noxlang.toml");
        toml << std::format(
            "[project]\n"
            "name = \"{}\"\n"
            "version = \"0.1.0\"\n"
            "entry = \"src/main.noxl\"\n",
            project_name
        );
    }
    {
        std::ofstream main_f(root / "src" / "main.noxl");
        main_f << std::format(
            "// {} — generated by `noxlang new`\n\n"
            "func main() {{\n"
            "    let project = \"{}\"\n"
            "    print(\"Hello from {{project}}!\")\n"
            "}}\n",
            project_name, project_name
        );
    }
    {
        std::ofstream test_f(root / "tests" / "basic_test.noxl");
        test_f <<
            "func check_math() <decides> -> bool {\n"
            "    (2 + 2 == 4)?\n"
            "    true\n"
            "}\n\n"
            "func main() {\n"
            "    if let ok = check_math() {\n"
            "        print(\"basic_test passed: {ok}\")\n"
            "    }\n"
            "}\n";
    }

    std::cout << std::format("Created NoxLang project `{}`:\n", project_name)
              << std::format("  {}/noxlang.toml\n", project_name)
              << std::format("  {}/src/main.noxl\n", project_name)
              << std::format("  {}/tests/basic_test.noxl\n", project_name);
    return 0;
}

int compile_bytecode_file(const std::string& path, const std::string& output_path) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }

    nox::TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(loaded->entry_source(), loaded->program, diag);
    if (!mod) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    std::filesystem::path out_bc = output_path.empty()
        ? std::filesystem::path(path).replace_extension(".noxc")
        : std::filesystem::path(output_path);

    auto saved = nox::save_module_file(out_bc, *mod);
    if (!saved) {
        std::cerr << "error: " << saved.error() << "\n";
        return 1;
    }
    std::cout << std::format("compiled bytecode cache: {}\n", out_bc.string());
    return 0;
}

int run_file(const std::string& path, std::ostream& out_stream = std::cout) {
    if (std::filesystem::path(path).extension() == ".noxc") {
        auto mod = nox::load_module_file(path);
        if (!mod) {
            std::cerr << "error: " << mod.error() << "\n";
            return 1;
        }
        nox::VM vm(out_stream);
        vm.load(std::move(*mod));
        auto result = vm.run(nullptr, nullptr, /*invoke_main=*/true);
        if (!result) {
            std::cerr << "runtime error: " << result.error() << "\n";
            return 1;
        }
        int safety_ticks = 0;
        while (vm.active_fiber_count() > 0 && safety_ticks++ < 10000) {
            auto tick_res = vm.tick(0.1, nullptr, nullptr);
            if (!tick_res) {
                std::cerr << "runtime error: " << tick_res.error() << "\n";
                return 1;
            }
        }
        return 0;
    }

    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(path, diag);
    if (!loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }

    nox::TypeChecker checker;
    if (!checker.check(loaded->program, diag)) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(loaded->entry_source(), loaded->program, diag);
    if (!mod) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    nox::VM vm(out_stream);
    vm.load(std::move(*mod));
    auto result = vm.run(&loaded->entry_source(), &diag, /*invoke_main=*/true);
    if (!result) {
        std::cerr << diag.format_all(loaded->entry_source());
        return 1;
    }

    int safety_ticks = 0;
    while (vm.active_fiber_count() > 0 && safety_ticks++ < 10000) {
        auto tick_res = vm.tick(0.1, &loaded->entry_source(), &diag);
        if (!tick_res) {
            std::cerr << diag.format_all(loaded->entry_source());
            return 1;
        }
    }
    return 0;
}

int run_project_tests(const std::string& dir) {
    const std::filesystem::path root(dir);
    if (!std::filesystem::exists(root)) {
        std::cerr << std::format("error: test directory `{}` not found\n", dir);
        return 1;
    }

    int passed = 0;
    int failed = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) continue;
        const std::string fname = entry.path().filename().string();
        if (!fname.ends_with("_test.noxl")) continue;

        std::ostringstream captured;
        const int rc = run_file(entry.path().string(), captured);
        if (rc == 0) {
            ++passed;
            std::cout << std::format("[PASS] {}\n", entry.path().string());
        } else {
            ++failed;
            std::cout << std::format("[FAIL] {}\n", entry.path().string());
        }
    }

    std::cout << std::format("\nNoxLang tests: {} passed, {} failed.\n", passed, failed);
    return failed == 0 ? 0 : 1;
}

int run_repl() {
    std::cout
        << std::format("NoxLang v{} Interactive REPL (Type-Checked)\n", nox::kVersion)
        << "Commands: :ast <code>, :tokens <code>, :quit\n";

    nox::TypeChecker checker;
    nox::Evaluator evaluator(std::cout);
    std::string line;
    std::size_t turn = 1;

    while (true) {
        std::cout << "nox> " << std::flush;
        if (!std::getline(std::cin, line)) break;
        if (line == ":quit" || line == ":q" || line == "exit") break;
        if (line.empty()) continue;

        const std::string name = std::format("<repl:{}>", turn++);

        if (line.starts_with(":tokens ")) {
            nox::SourceFile source(name, line.substr(8));
            dump_tokens(source);
            continue;
        }
        if (line.starts_with(":ast ")) {
            nox::SourceFile source(name, line.substr(5));
            nox::DiagnosticEngine diag;
            nox::Lexer lex(source, diag);
            auto toks = lex.tokenize();
            nox::Parser parser(source, toks, diag);
            auto prog = parser.parse_program();
            if (diag.has_errors()) std::cerr << diag.format_all(source);
            else std::cout << nox::dump_ast(prog);
            continue;
        }

        nox::SourceFile source(name, line);
        nox::DiagnosticEngine diagnostics;
        nox::Lexer lexer(source, diagnostics);
        const auto tokens = lexer.tokenize();
        if (diagnostics.has_errors()) {
            std::cerr << diagnostics.format_all(source);
            continue;
        }

        nox::Parser parser(source, tokens, diagnostics);
        auto program = std::make_shared<nox::Program>(parser.parse_program());
        if (diagnostics.has_errors()) {
            std::cerr << diagnostics.format_all(source);
            continue;
        }

        if (!checker.check(*program, diagnostics)) {
            std::cerr << diagnostics.format_all(source);
            continue;
        }

        auto result = evaluator.execute_owned(source, program, diagnostics, /*invoke_main=*/false);
        if (!result) {
            std::cerr << diagnostics.format_all(source);
            continue;
        }
        if (!result->is_void()) {
            std::cout << "=> " << result->to_string() << " : " << result->type_name() << "\n";
        }
    }
    return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        print_help();
        return 0;
    }

    const std::string_view cmd = argv[1];
    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        print_help();
        return 0;
    }
    if (cmd == "--version" || cmd == "-v" || cmd == "version") {
        std::cout << std::format("noxlang {}\n", nox::kVersion);
        return 0;
    }
    if (cmd == "repl") return run_repl();
    if (cmd == "lsp") {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        nox::LspServer server(std::cin, std::cout);
        return server.run();
    }
    if (cmd == "dap") {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        nox::DapServer server(std::cin, std::cout);
        return server.run();
    }
    if (cmd == "compile-bc") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `compile-bc`\n";
            return 1;
        }
        std::string out_path;
        if (argc >= 5 && std::string_view(argv[3]) == "-o") {
            out_path = argv[4];
        }
        return compile_bytecode_file(argv[2], out_path);
    }
    if (cmd == "new") {
        if (argc < 3) {
            std::cerr << "error: expected project name after `new`\n";
            return 1;
        }
        return scaffold_new_project(argv[2]);
    }
    if (cmd == "test") {
        const std::string dir = (argc >= 3) ? argv[2] : ".";
        return run_project_tests(dir);
    }
    if (cmd == "bench") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `bench`\n";
            return 1;
        }
        return bench_file(argv[2]);
    }
    if (cmd == "profile") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `profile`\n";
            return 1;
        }
        return profile_file(argv[2]);
    }
    if (cmd == "run") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `run`\n";
            return 1;
        }
        return run_file(argv[2]);
    }
    if (cmd == "build") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `build`\n";
            return 1;
        }
        std::string src_path;
        std::string out_path;
        bool debug_symbols = false;
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--debug" || arg == "-g") debug_symbols = true;
            else if (arg == "-o" && i + 1 < argc) out_path = argv[++i];
            else if (src_path.empty()) src_path = std::string(arg);
        }
        if (src_path.empty()) {
            std::cerr << "error: expected a `.noxl` file path after `build`\n";
            return 1;
        }
        return build_native_file(src_path, out_path, debug_symbols);
    }
    if (cmd == "emit-cpp") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `emit-cpp`\n";
            return 1;
        }
        return emit_cpp_file(argv[2]);
    }
    if (cmd == "check") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `check`\n";
            return 1;
        }
        return check_file(argv[2]);
    }
    if (cmd == "fmt") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `fmt`\n";
            return 1;
        }
        bool check_only = false;
        bool to_stdout = false;
        std::string target_path;
        for (int i = 2; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--check") check_only = true;
            else if (arg == "--stdout") to_stdout = true;
            else if (target_path.empty()) target_path = std::string(arg);
        }
        if (target_path.empty()) {
            std::cerr << "error: expected a `.noxl` file path after `fmt`\n";
            return 1;
        }
        return format_file(target_path, check_only, to_stdout);
    }
    if (cmd == "disasm") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `disasm`\n";
            return 1;
        }
        return disasm_file(argv[2]);
    }
    if (cmd == "ast") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `ast`\n";
            return 1;
        }
        return dump_ast_file(argv[2]);
    }
    if (cmd == "tokens") {
        if (argc < 3) {
            std::cerr << "error: expected a `.noxl` file path after `tokens`\n";
            return 1;
        }
        auto content = read_file(argv[2]);
        if (!content) {
            std::cerr << "error: " << content.error() << "\n";
            return 1;
        }
        nox::SourceFile source(argv[2], std::move(*content));
        return dump_tokens(source);
    }

    if (cmd.ends_with(nox::kFileExtension) || cmd.ends_with(".noxc")) {
        return run_file(std::string(cmd));
    }

    std::cerr << std::format("error: unknown command `{}`\n\n", cmd);
    print_help();
    return 1;
}
