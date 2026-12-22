#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string run_vm_source(const std::string& code) {
    nox::SourceFile source("tier3_test.noxl", code);
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    INFO(diag.format_all(source));
    REQUIRE_FALSE(diag.has_errors());

    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    INFO(diag.format_all(source));
    REQUIRE_FALSE(diag.has_errors());

    nox::TypeChecker checker;
    const bool ok = checker.check(program, diag);
    INFO(diag.format_all(source));
    REQUIRE(ok);

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    INFO(diag.format_all(source));
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    auto res = vm.run(&source, &diag, true);
    INFO(diag.format_all(source));
    REQUIRE(res.has_value());
    return out.str();
}

std::string run_native_source(const std::string& code, const std::string& tag) {
    nox::SourceFile source(tag + ".noxl", code);
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    INFO(diag.format_all(source));
    REQUIRE_FALSE(diag.has_errors());

    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    INFO(diag.format_all(source));
    REQUIRE_FALSE(diag.has_errors());

    nox::TypeChecker checker;
    const bool ok = checker.check(program, diag);
    INFO(diag.format_all(source));
    REQUIRE(ok);

    nox::CppCodegen codegen;
    auto cpp = codegen.generate(program, diag);
    INFO(diag.format_all(source));
    REQUIRE(cpp.has_value());

    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_tier3_tests";
    std::filesystem::create_directories(tmp_dir);
    const auto cpp_file = tmp_dir / (tag + ".cpp");
    const auto exe_file = tmp_dir / (tag + ".exe");
    const auto out_file = tmp_dir / (tag + ".out.txt");

    {
        std::ofstream f(cpp_file, std::ios::binary);
        REQUIRE(f.good());
        f << *cpp;
    }

    const std::string compile_cmd =
        "g++ -std=c++23 -O2 \"" + cpp_file.string() + "\" -o \"" + exe_file.string() + "\"";
    INFO("Generated C++:\n" << *cpp);
    REQUIRE(std::system(compile_cmd.c_str()) == 0);

#ifdef _WIN32
    const std::string run_cmd =
        "cmd /c \"\"" + exe_file.string() + "\" > \"" + out_file.string() + "\"\"";
#else
    const std::string run_cmd =
        "\"" + exe_file.string() + "\" > \"" + out_file.string() + "\"";
#endif
    REQUIRE(std::system(run_cmd.c_str()) == 0);

    std::ifstream in(out_file, std::ios::binary);
    REQUIRE(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    std::erase(text, '\r');
    return text;
}

bool typecheck_only(const std::string& code, std::string* diag_out = nullptr) {
    nox::SourceFile source("check.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    if (diag.has_errors()) {
        if (diag_out) *diag_out = diag.format_all(source);
        return false;
    }
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    if (diag.has_errors()) {
        if (diag_out) *diag_out = diag.format_all(source);
        return false;
    }
    nox::TypeChecker checker;
    const bool ok = checker.check(program, diag);
    if (diag_out) *diag_out = diag.format_all(source);
    return ok;
}

std::string dap_frame(const std::string& json) {
    return std::format("Content-Length: {}\r\n\r\n{}", json.size(), json);
}

} // namespace

TEST_CASE("User-defined generics (struct, class, func, nested) match across VM and Native C++23", "[tier3][generics]") {
    const std::string code = R"(
struct Pair<A, B> {
    let first: A
    let second: B
}

class Box<T> {
    var item: T
    func get_item() -> T {
        self.item
    }
    func replace(next: T) {
        self.item = next
    }
}

func identity<T>(x: T) -> T {
    x
}

func main() {
    let p: Pair<int, string> = Pair<int, string>(42, "Nox")
    print("{p.first}:{p.second}")

    let b: Box<int> = Box<int>(10)
    b.replace(99)
    print(b.get_item())

    let nested: Box<Pair<int, string>> = Box<Pair<int, string>>(p)
    let inner = nested.get_item()
    print("{inner.second}={inner.first}")

    print(identity<int>(7))
    print(identity<string>("generic"))
}
)";

    const std::string expected =
        "42:Nox\n"
        "99\n"
        "Nox=42\n"
        "7\n"
        "generic\n";

    REQUIRE(run_vm_source(code) == expected);
    REQUIRE(run_native_source(code, "tier3_generics") == expected);
}

TEST_CASE("Weak<T> references track object lifetime and expire cleanly on GC / destruction", "[tier3][weak]") {
    // 1. Type checker rejects Weak<value_type>
    std::string err;
    REQUIRE_FALSE(typecheck_only(R"(
struct Vec2 { let x: float = 0.0 }
func main() {
    let v = Vec2(1.0)
    let w: Weak<Vec2> = Weak<Vec2>(v)
}
)", &err));
    REQUIRE(err.find("reference") != std::string::npos);

    // 2. VM test: explicit GC sweep expires Weak<Hero> once strong global is dropped
    const std::string vm_code = R"(
class Hero {
    var name: string
    var hp: int = 100
}

var strong_ref: Hero? = Hero("Aria", 80)
var weak_ref: Weak<Hero> = Weak<Hero>(Hero("Temp", 10))

func setup() {
    if let h = strong_ref {
        weak_ref = weak(h)
    }
}

func check_status() -> string {
    if let h = weak_ref.get() {
        "alive:{h.name}:{h.hp}:{weak_ref.is_alive()}"
    } else {
        "expired:{weak_ref.is_alive()}"
    }
}

func drop_strong() {
    strong_ref = none
}
)";

    nox::SourceFile source("weak_vm.noxl", vm_code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    REQUIRE_FALSE(diag.has_errors());
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    REQUIRE_FALSE(diag.has_errors());
    nox::TypeChecker checker;
    const bool ok = checker.check(program, diag);
    INFO(diag.format_all(source));
    REQUIRE(ok);
    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    REQUIRE(vm.run(&source, &diag, false).has_value());
    REQUIRE(vm.call("setup", {}, &source, &diag).has_value());

    auto before = vm.call("check_status", {}, &source, &diag);
    REQUIRE(before.has_value());
    REQUIRE(before->to_string() == "alive:Aria:80:true");

    // Still alive after GC while strong_ref holds it
    vm.collect_garbage();
    auto still_alive = vm.call("check_status", {}, &source, &diag);
    REQUIRE(still_alive.has_value());
    REQUIRE(still_alive->to_string() == "alive:Aria:80:true");

    // Drop strong_ref -> GC sweeps Hero -> Weak<Hero> becomes expired!
    REQUIRE(vm.call("drop_strong", {}, &source, &diag).has_value());
    vm.collect_garbage();
    auto after = vm.call("check_status", {}, &source, &diag);
    REQUIRE(after.has_value());
    REQUIRE(after->to_string() == "expired:false");

    // 3. Native C++23 test: Weak<Hero> expires deterministically when strong Ptr leaves scope
    const std::string native_code = R"(
class Hero {
    var name: string
    var hp: int = 100
}

func main() {
    var w: Weak<Hero>? = none
    if true {
        let h = Hero("Aria", 80)
        w = Weak<Hero>(h)
        if let wr = w {
            if let alive = wr.get() {
                print("inside:{alive.name}:{wr.is_alive()}")
            }
        }
    }
    if let wr = w {
        if let alive = wr.get() {
            print("leaked:{alive.name}")
        } else {
            print("outside:expired:{wr.is_alive()}")
        }
    }
}
)";
    const std::string expected_native =
        "inside:Aria:true\n"
        "outside:expired:false\n";
    REQUIRE(run_native_source(native_code, "tier3_weak") == expected_native);
}

TEST_CASE("Incremental tri-color GC reclaims cyclic garbage in bounded work slices", "[tier3][gc]") {
    const std::string code = R"(
class Node {
    var id: int
    var next: Node? = none
}

var root: Node = Node(1, none)
var weak_garbage: Weak<Node>? = none

func build_garbage(count: int) {
    var i = 0
    while i < count {
        let a = Node(100 + i, none)
        let b = Node(200 + i, a)
        a.next = b
        if i == 0 {
            weak_garbage = weak(a)
        }
        i += 1
    }
}

func is_weak_alive() -> bool {
    if let w = weak_garbage {
        return w.is_alive()
    }
    return false
}
)";

    nox::SourceFile source("inc_gc.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));
    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    REQUIRE(vm.run(&source, &diag, false).has_value());
    REQUIRE(vm.call("build_garbage", {nox::VMValue{std::int64_t{40}}}, &source, &diag).has_value());

    const auto before_stats = vm.gc_stats();
    REQUIRE(before_stats.live_objects >= 80);

    // Step incrementally with tiny work budget = 8 objects per slice
    int slices = 0;
    bool saw_in_progress = false;
    while (!vm.gc_step(8)) {
        if (vm.gc_in_progress()) saw_in_progress = true;
        ++slices;
        REQUIRE(slices < 500);
    }
    REQUIRE(saw_in_progress);
    REQUIRE(slices >= 2);
    REQUIRE_FALSE(vm.gc_in_progress());

    const auto after_stats = vm.gc_stats();
    REQUIRE(after_stats.total_collections >= before_stats.total_collections + 1);
    REQUIRE(after_stats.live_objects < before_stats.live_objects);

    // Live root survived; cyclic garbage weak ref expired!
    auto alive_res = vm.call("is_weak_alive", {}, &source, &diag);
    REQUIRE(alive_res.has_value());
    REQUIRE(alive_res->as_bool() == false);

    auto root_val = vm.get_global("root");
    REQUIRE(root_val.has_value());
    REQUIRE(root_val->is_instance());
}

TEST_CASE("@persistable validates schemas at compile time and to_json matches VM and Native C++23", "[tier3][persistable][json]") {
    // 1. Rejects non-persistable fields inside `@persistable` types
    std::string err1;
    REQUIRE_FALSE(typecheck_only(R"(
class RuntimeHandle { var id: int = 1 }
@persistable
class BadSave1 {
    var target: Weak<RuntimeHandle>
}
)", &err1));
    REQUIRE(err1.find("@persistable") != std::string::npos);

    std::string err2;
    REQUIRE_FALSE(typecheck_only(R"(
@persistable
class BadSave2 {
    var cb: (int) -> int
}
)", &err2));
    REQUIRE(err2.find("@persistable") != std::string::npos);

    std::string err3;
    REQUIRE_FALSE(typecheck_only(R"(
class NonPersist { var x: int = 0 }
@persistable
class BadSave3 {
    var nested: NonPersist
}
)", &err3));
    REQUIRE(err3.find("@persistable") != std::string::npos);

    // 2. Valid `@persistable` hierarchy serializes identically via `to_json` in VM and Native C++23
    const std::string code = R"(
enum Rarity { Common, Epic, Legendary }

@persistable
struct Item {
    let name: string
    let rarity: Rarity
}

@persistable
class SaveData {
    var player: string
    var level: int = 1
    var title: string? = none
    var items: [Item]
    var stats: Map<string, int>
}

func main() {
    let items: [Item] = [Item("Blade", Rarity::Epic), Item("Shield", Rarity::Common)]
    let stats: Map<string, int> = map { "str" => 15, "agi" => 12 }
    let save = SaveData("Kael \"The Bold\"", 10, none, items, stats)
    print(to_json(save))
}
)";

    const std::string expected =
        "{\"player\":\"Kael \\\"The Bold\\\"\",\"level\":10,\"title\":null,\"items\":[{\"name\":\"Blade\",\"rarity\":\"Rarity::Epic\"},{\"name\":\"Shield\",\"rarity\":\"Rarity::Common\"}],\"stats\":{\"agi\":12,\"str\":15}}\n";

    REQUIRE(run_vm_source(code) == expected);
    REQUIRE(run_native_source(code, "tier3_json") == expected);
}

TEST_CASE("Binary .noxc bytecode cache round-trips cleanly and runs without re-parsing", "[tier3][noxc]") {
    const std::string code = R"(
struct Vec2 {
    let x: float = 0.0
    let y: float = 0.0
}

class Player {
    @export(min=0, max=100, category="Combat")
    var hp: int = 100
    var pos: Vec2 = Vec2(1.0, 2.0)

    func damage(amount: int = 10) -> int {
        self.hp -= amount
        self.hp
    }
}

func main() {
    let p = Player()
    print(p.damage())
    print(p.damage(25))
    print(p.pos)
}
)";

    nox::SourceFile source("cache_test.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));
    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    const auto tmp_bc = std::filesystem::temp_directory_path() / "noxlang_tier3_tests" / "cache_test.noxc";
    auto saved = nox::save_module_file(tmp_bc, *mod);
    REQUIRE(saved.has_value());

    auto loaded = nox::load_module_file(tmp_bc);
    REQUIRE(loaded.has_value());

    // Execute deserialized module on a brand-new VM (no SourceFile needed!)
    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*loaded));
    auto res = vm.run(nullptr, nullptr, true);
    REQUIRE(res.has_value());
    REQUIRE(out.str() == "90\n65\nVec2(x: 1, y: 2)\n");

    // Verify corrupt header is cleanly rejected
    const std::vector<std::uint8_t> bad_bytes = {'B', 'A', 'D', '!', 0, 0, 0, 0};
    auto bad = nox::deserialize_module(bad_bytes);
    REQUIRE_FALSE(bad.has_value());
}

TEST_CASE("DAP step-debugger hits breakpoints, inspects stack & locals, steps, and terminates cleanly", "[tier3][dap]") {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_tier3_tests";
    std::filesystem::create_directories(tmp_dir);
    const auto script_path = tmp_dir / "dap_sample.noxl";

    {
        std::ofstream f(script_path, std::ios::binary);
        f << "func compute(x: int) -> int {\n"      // line 1
          << "    let doubled = x * 2\n"           // line 2
          << "    let total = doubled + 5\n"       // line 3
          << "    return total\n"                  // line 4
          << "}\n"                                 // line 5
          << "func main() {\n"                     // line 6
          << "    let ans = compute(21)\n"         // line 7
          << "    print(\"ans={ans}\")\n"          // line 8
          << "}\n";                                // line 9
    }

    // Escape backslashes for JSON string
    std::string escaped_path;
    for (char c : script_path.string()) {
        if (c == '\\') escaped_path += "\\\\";
        else escaped_path.push_back(c);
    }

    // Drive a complete DAP debugging session:
    // 1. initialize -> launch -> setBreakpoints(line 3) -> configurationDone
    // 2. When stopped on line 3: request threads, stackTrace, scopes, variables
    // 3. Step over (`next`) to line 4, then `continue` to end -> disconnect
    std::string input_stream_data;
    input_stream_data += dap_frame(R"({"seq":1,"type":"request","command":"initialize","arguments":{}})");
    input_stream_data += dap_frame(std::format(R"({{"seq":2,"type":"request","command":"launch","arguments":{{"program":"{}"}}}})", escaped_path));
    input_stream_data += dap_frame(std::format(R"({{"seq":3,"type":"request","command":"setBreakpoints","arguments":{{"source":{{"path":"{}"}},"breakpoints":[{{"line":3}}]}}}})", escaped_path));
    input_stream_data += dap_frame(R"({"seq":4,"type":"request","command":"configurationDone","arguments":{}})");
    // Paused at line 3 inside compute(21): inspect stack & locals
    input_stream_data += dap_frame(R"({"seq":5,"type":"request","command":"threads"})");
    input_stream_data += dap_frame(R"({"seq":6,"type":"request","command":"stackTrace","arguments":{"threadId":1}})");
    input_stream_data += dap_frame(R"({"seq":7,"type":"request","command":"scopes","arguments":{"frameId":1}})");
    input_stream_data += dap_frame(R"({"seq":8,"type":"request","command":"variables","arguments":{"variablesReference":1}})");
    // Step over to line 4, then continue to completion
    input_stream_data += dap_frame(R"({"seq":9,"type":"request","command":"next","arguments":{"threadId":1}})");
    input_stream_data += dap_frame(R"({"seq":10,"type":"request","command":"variables","arguments":{"variablesReference":1}})");
    input_stream_data += dap_frame(R"({"seq":11,"type":"request","command":"continue","arguments":{"threadId":1}})");
    input_stream_data += dap_frame(R"({"seq":12,"type":"request","command":"disconnect","arguments":{}})");

    std::istringstream in(input_stream_data);
    std::ostringstream out;
    nox::DapServer server(in, out);
    REQUIRE(server.run() == 0);

    const std::string wire = out.str();
    INFO("DAP wire output:\n" << wire);
    REQUIRE(wire.find("\"event\":\"initialized\"") != std::string::npos);
    REQUIRE(wire.find("\"reason\":\"breakpoint\"") != std::string::npos);
    REQUIRE(wire.find("\"name\":\"compute\"") != std::string::npos);
    REQUIRE(wire.find("\"name\":\"doubled\",\"value\":\"42\"") != std::string::npos);
    REQUIRE(wire.find("\"reason\":\"step\"") != std::string::npos);
    REQUIRE(wire.find("\"name\":\"total\",\"value\":\"47\"") != std::string::npos);
    REQUIRE(wire.find("ans=47") != std::string::npos);
    REQUIRE(wire.find("\"event\":\"terminated\"") != std::string::npos);
}
