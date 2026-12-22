#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string run_vm_source(const std::string& code) {
    nox::SourceFile source("tier1_batch1.noxl", code);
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

    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_tier1_tests";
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
    const std::string run_cmd = "cmd /c \"\"" + exe_file.string() + "\" > \"" + out_file.string() + "\"\"";
#else
    const std::string run_cmd = "\"" + exe_file.string() + "\" > \"" + out_file.string() + "\"";
#endif
    REQUIRE(std::system(run_cmd.c_str()) == 0);

    std::ifstream out_in(out_file, std::ios::binary);
    REQUIRE(out_in.good());
    std::ostringstream ss;
    ss << out_in.rdbuf();
    std::string result = ss.str();
    // Normalize CRLF -> LF for exact comparison with VM output
    std::string normalized;
    normalized.reserve(result.size());
    for (char c : result) {
        if (c != '\r') normalized.push_back(c);
    }
    return normalized;
}

bool check_type_errors(const std::string& code, std::string& err_out) {
    nox::SourceFile source("err_test.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    if (diag.has_errors()) {
        err_out = diag.format_all(source);
        return true;
    }
    nox::TypeChecker checker;
    (void)checker.check(program, diag);
    err_out = diag.format_all(source);
    return diag.has_errors();
}

} // namespace

TEST_CASE("Optionals (T?, none, ??, ?., if let, opt? in <decides>) match across VM and Native C++23", "[tier1][optionals]") {
    const std::string code = R"NOX(
struct Vec2 {
    x: float
    y: float
}

class Weapon {
    var name: string
    var damage: int
}

class Hero {
    var name: string
    var weapon: Weapon? = none
}

var fallback_runs: int = 0

func compute_fallback() -> int {
    fallback_runs += 1
    999
}

func find_id(ok: bool) -> int? {
    if ok { 42 } else { none }
}

func safe_div(a: int, b: int) <decides> -> int {
    (b != 0)?
    a / b
}

func double_found(ok: bool) <decides> -> int {
    let id = find_id(ok)?
    id * 2
}

func main() {
    var maybe: int? = none
    print("init:", maybe, maybe == none, none == none)

    maybe = 17
    print("set:", maybe, maybe != none, maybe == 17)

    // `if let` on T? including `bool?` holding `false`
    let flag: bool? = false
    let flag_res = if let b = flag { "got_" + str(b) } else { "was_none" }
    print("bool_opt:", flag_res)

    let empty_str: string? = none
    let str_res = if let s = empty_str { s } else { "default_name" }
    print("str_opt:", str_res)

    // `??` coalescing with short-circuiting & chaining
    let a: int? = none
    let b: int? = 77
    print("coalesce:", b ?? compute_fallback(), "runs:", fallback_runs)
    print("coalesce_miss:", a ?? compute_fallback(), "runs:", fallback_runs)
    print("chain:", a ?? b ?? 0)

    // Unified `??` on `<decides>` calls and failable Map `.get()`
    let inv = map { "sword" => 10, "potion" => 3 }
    print("map_coalesce:", inv.get("sword") ?? 0, inv.get("arrow") ?? -1)
    print("decides_coalesce:", safe_div(20, 4) ?? -1, safe_div(20, 0) ?? -1)

    // `?.` safe navigation (struct & chained class)
    let p_none: Vec2? = none
    let p_some: Vec2? = Vec2(3.5, 4.5)
    print("struct_safe:", p_none?.x ?? -1.0, p_some?.x ?? -1.0)

    let h_none: Hero? = none
    let h_unarmed: Hero? = Hero("Aria")
    let h_armed: Hero? = Hero("Kael", Weapon("Excalibur", 55))
    print("chain_safe:", h_none?.weapon?.damage ?? 0, h_unarmed?.weapon?.damage ?? 0, h_armed?.weapon?.damage ?? 0)

    // `opt?` unwrapping inside `<decides>`
    print("try_opt:", double_found(true) ?? -1, double_found(false) ?? -1)
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "optionals_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("init: none true true\n") != std::string::npos);
    REQUIRE(vm_out.find("set: 17 true true\n") != std::string::npos);
    REQUIRE(vm_out.find("bool_opt: got_false\n") != std::string::npos);
    REQUIRE(vm_out.find("str_opt: default_name\n") != std::string::npos);
    REQUIRE(vm_out.find("coalesce: 77 runs: 0\n") != std::string::npos);
    REQUIRE(vm_out.find("coalesce_miss: 999 runs: 1\n") != std::string::npos);
    REQUIRE(vm_out.find("chain: 77\n") != std::string::npos);
    REQUIRE(vm_out.find("map_coalesce: 10 -1\n") != std::string::npos);
    REQUIRE(vm_out.find("decides_coalesce: 5 -1\n") != std::string::npos);
    REQUIRE(vm_out.find("struct_safe: -1 3.5\n") != std::string::npos);
    REQUIRE(vm_out.find("chain_safe: 0 0 55\n") != std::string::npos);
    REQUIRE(vm_out.find("try_opt: 84 -1\n") != std::string::npos);
}

TEST_CASE("Default function & method parameters match across VM and Native C++23", "[tier1][defaults]") {
    const std::string code = R"NOX(
struct Vec2 {
    x: float
    y: float

    func scaled(factor: float = 2.0, offset: float = 0.0) -> Vec2 {
        Vec2(self.x * factor + offset, self.y * factor + offset)
    }
}

class Spawner {
    var prefix: string

    func describe(count: int = 1, tag: string? = none) -> string {
        let label = tag ?? "default"
        "{self.prefix}:{count}:{label}"
    }
}

func spawn_vfx(id: int, scale: float = 1.0, looping: bool = false) -> string {
    "vfx({id}, {scale}, {looping})"
}

func main() {
    print(spawn_vfx(1))
    print(spawn_vfx(2, 2.5))
    print(spawn_vfx(3, 0.5, true))

    let v = Vec2(3.0, 4.0)
    print(v.scaled())
    print(v.scaled(3.0))
    print(v.scaled(2.0, 1.0))

    let sp = Spawner("Goblin")
    print(sp.describe())
    print(sp.describe(5))
    print(sp.describe(3, "boss"))
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "defaults_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("vfx(1, 1, false)\n") != std::string::npos);
    REQUIRE(vm_out.find("vfx(2, 2.5, false)\n") != std::string::npos);
    REQUIRE(vm_out.find("vfx(3, 0.5, true)\n") != std::string::npos);
    REQUIRE(vm_out.find("Vec2(x: 6, y: 8)\n") != std::string::npos);
    REQUIRE(vm_out.find("Vec2(x: 9, y: 12)\n") != std::string::npos);
    REQUIRE(vm_out.find("Vec2(x: 7, y: 9)\n") != std::string::npos);
    REQUIRE(vm_out.find("Goblin:1:default\n") != std::string::npos);
    REQUIRE(vm_out.find("Goblin:5:default\n") != std::string::npos);
    REQUIRE(vm_out.find("Goblin:3:boss\n") != std::string::npos);
}

TEST_CASE("C++ host VM::call supports default function parameters", "[tier1][defaults][vm]") {
    const std::string code = R"NOX(
func damage(base: int, mult: int = 2, bonus: int = 5) -> int {
    base * mult + bonus
}
)NOX";
    nox::SourceFile source("host_defaults.noxl", code);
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

    auto r1 = vm.call("damage", {nox::VMValue{std::int64_t{10}}});
    REQUIRE(r1.has_value());
    REQUIRE(r1->as_int() == 25);

    auto r2 = vm.call("damage", {nox::VMValue{std::int64_t{10}}, nox::VMValue{std::int64_t{3}}});
    REQUIRE(r2.has_value());
    REQUIRE(r2->as_int() == 35);

    auto r3 = vm.call("damage", {nox::VMValue{std::int64_t{10}}, nox::VMValue{std::int64_t{3}}, nox::VMValue{std::int64_t{1}}});
    REQUIRE(r3.has_value());
    REQUIRE(r3->as_int() == 31);
}

TEST_CASE("Game stdlib (Math, Random, String, List, Map) matches across VM and Native C++23", "[tier1][stdlib]") {
    const std::string code = R"NOX(
struct Point {
    x: int
    y: int
}

func main() {
    // Math
    print("sign:", sign(-10), sign(0), sign(7), sign(-2.5), sign(0.0), sign(3.2))
    print("move_toward:", move_toward(0.0, 10.0, 3.0), move_toward(8.0, 10.0, 5.0), move_toward(10.0, 2.0, 3.0))
    print("smoothstep:", smoothstep(0.0, 10.0, -5.0), smoothstep(0.0, 10.0, 5.0), smoothstep(0.0, 10.0, 15.0))
    print("deg_rad:", round(rad_to_deg(deg_to_rad(180.0))), round(rad_to_deg(atan2(1.0, 1.0))))
    print("trig:", round(rad_to_deg(asin(1.0))), round(rad_to_deg(acos(0.0))))

    // Random range sanity
    var rf_ok: bool = true
    var ri_ok: bool = true
    for i in 0..50 {
        let f = rand_float()
        if f < 0.0 || f >= 1.0 { rf_ok = false }
        let n = rand_int(5, 10)
        if n < 5 || n > 10 { ri_ok = false }
    }
    print("rand_ok:", rf_ok, ri_ok)

    // String methods
    let raw = "  Hello, NoxLang World!  "
    print("str_len:", raw.len(), "".is_empty(), raw.is_empty())
    let trimmed = raw.trim()
    print("trim:", trimmed)
    print("case:", trimmed.to_upper(), "|", trimmed.to_lower())
    print("checks:", trimmed.starts_with("Hello"), trimmed.ends_with("World!"), trimmed.contains("NoxLang"), trimmed.contains("Rust"))
    print("replace:", "a-b-c".replace("-", "::"))
    let parts = "fire,ice,lightning".split(",")
    print("split:", parts.len(), parts[0], parts[1], parts[2])

    // List methods
    let nums = [10, 20, 30, 40]
    print("list_contains:", nums.contains(20), nums.contains(99))
    let removed = nums.remove_at(1)
    print("remove_at:", removed, nums)
    nums.clear()
    print("list_clear:", nums.len(), nums.is_empty())

    let pts = [Point(1, 2), Point(3, 4)]
    print("struct_contains:", pts.contains(Point(3, 4)), pts.contains(Point(9, 9)))

    // Map methods
    let m = map { "hp" => 100, "mp" => 50 }
    let ks = m.keys()
    let vs = m.values()
    print("map_kv:", ks.len(), ks.contains("hp"), ks.contains("mp"), vs.len(), vs.contains(100), vs.contains(50))
    m.clear()
    print("map_clear:", m.len(), m.is_empty())
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "stdlib_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("sign: -1 0 1 -1 0 1\n") != std::string::npos);
    REQUIRE(vm_out.find("move_toward: 3 10 7\n") != std::string::npos);
    REQUIRE(vm_out.find("smoothstep: 0 0.5 1\n") != std::string::npos);
    REQUIRE(vm_out.find("deg_rad: 180 45\n") != std::string::npos);
    REQUIRE(vm_out.find("trig: 90 90\n") != std::string::npos);
    REQUIRE(vm_out.find("rand_ok: true true\n") != std::string::npos);
    REQUIRE(vm_out.find("str_len: 25 true false\n") != std::string::npos);
    REQUIRE(vm_out.find("trim: Hello, NoxLang World!\n") != std::string::npos);
    REQUIRE(vm_out.find("case: HELLO, NOXLANG WORLD! | hello, noxlang world!\n") != std::string::npos);
    REQUIRE(vm_out.find("checks: true true true false\n") != std::string::npos);
    REQUIRE(vm_out.find("replace: a::b::c\n") != std::string::npos);
    REQUIRE(vm_out.find("split: 3 fire ice lightning\n") != std::string::npos);
    REQUIRE(vm_out.find("list_contains: true false\n") != std::string::npos);
    REQUIRE(vm_out.find("remove_at: 20 [10, 30, 40]\n") != std::string::npos);
    REQUIRE(vm_out.find("list_clear: 0 true\n") != std::string::npos);
    REQUIRE(vm_out.find("struct_contains: true false\n") != std::string::npos);
    REQUIRE(vm_out.find("map_kv: 2 true true 2 true true\n") != std::string::npos);
    REQUIRE(vm_out.find("map_clear: 0 true\n") != std::string::npos);
}

TEST_CASE("Type safety rejects invalid optional & default parameter usage", "[tier1][sema]") {
    std::string err;

    // Cannot assign T? to T without unwrapping
    REQUIRE(check_type_errors(R"NOX(
func main() {
    let a: int? = 5
    let b: int = a
}
)NOX", err));
    REQUIRE(err.find("cannot initialize") != std::string::npos);

    // Cannot infer `none` without explicit `T?` annotation
    REQUIRE(check_type_errors(R"NOX(
func main() {
    let x = none
}
)NOX", err));
    REQUIRE(err.find("none") != std::string::npos);

    // Non-default parameter after default parameter is a parse error
    REQUIRE(check_type_errors(R"NOX(
func bad(a: int = 1, b: int) -> int { a + b }
)NOX", err));
    REQUIRE(err.find("default") != std::string::npos);

    // Safe navigation `?.` requires optional receiver
    REQUIRE(check_type_errors(R"NOX(
struct V { x: int }
func main() {
    let v = V(1)
    let y = v?.x
}
)NOX", err));
    REQUIRE(err.find("?.") != std::string::npos);
}
