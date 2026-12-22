#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string run_vm_source(const std::string& code, bool tick_until_idle = false) {
    nox::SourceFile source("tier2_test.noxl", code);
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

    if (tick_until_idle) {
        for (int step = 0; step < 200 && vm.active_fiber_count() > 0; ++step) {
            auto active = vm.tick(0.25, &source, &diag);
            INFO(diag.format_all(source));
            REQUIRE(active.has_value());
        }
        REQUIRE(vm.active_fiber_count() == 0);
    }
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

    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_tier2_tests";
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
    std::string raw = ss.str();
    std::string norm;
    norm.reserve(raw.size());
    for (char c : raw) {
        if (c != '\r') norm.push_back(c);
    }
    return norm;
}

} // namespace

TEST_CASE("Verse <transacts> automatically rolls back field, list, map, and global mutations on failure (VM + Native)", "[tier2][transacts]") {
    const std::string code = R"NOX(
class ShopAccount {
    var gold: int = 100
    var items: [string] = ["rusty_sword"]
    var stock: Map<string, int> = map { "elixir" => 1 }

    func buy(item: string, price: int, require_stock: bool) <decides> <transacts> -> int {
        // Mutate state BEFORE checking all conditions!
        self.gold -= price
        self.items.push(item)
        let cur = self.stock.get(item)?
        self.stock[item] = cur - 1
        if require_stock {
            (cur > 1)?
        }
        (self.gold >= 0)?
        self.gold
    }
}

func main() {
    let acc = ShopAccount()

    // Case 1: Fails mid-way because cur == 1 (not > 1) -> ALL mutations MUST roll back!
    let r1 = acc.buy("elixir", 40, true) ?? -1
    print("fail1:", r1, "gold:", acc.gold, "items:", acc.items, "stock:", acc.stock.get("elixir") ?? -99)

    // Case 2: Fails because gold goes negative -> ALL mutations MUST roll back!
    let r2 = acc.buy("elixir", 500, false) ?? -1
    print("fail2:", r2, "gold:", acc.gold, "items:", acc.items, "stock:", acc.stock.get("elixir") ?? -99)

    // Case 3: Succeeds -> ALL mutations commit!
    let r3 = acc.buy("elixir", 40, false) ?? -1
    print("ok:", r3, "gold:", acc.gold, "items:", acc.items, "stock:", acc.stock.get("elixir") ?? -99)
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "transacts_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("fail1: -1 gold: 100 items: [rusty_sword] stock: 1\n") != std::string::npos);
    REQUIRE(vm_out.find("fail2: -1 gold: 100 items: [rusty_sword] stock: 1\n") != std::string::npos);
    REQUIRE(vm_out.find("ok: 60 gold: 60 items: [rusty_sword, elixir] stock: 0\n") != std::string::npos);
}

TEST_CASE("Tagged-union enums with data payloads and match destructuring match across VM and Native C++23", "[tier2][enum]") {
    const std::string code = R"NOX(
enum Damage {
    Blocked,
    Hit(float),
    Crit(float, string),
}

func describe(d: Damage) -> string {
    match d {
        Damage::Blocked => "blocked",
        Damage::Hit(amount) => "hit:" + str(amount),
        Damage::Crit(amount, tag) => "crit:" + tag + ":" + str(amount),
    }
}

func main() {
    let d1 = Damage::Blocked
    let d2 = Damage::Hit(25.5)
    let d3 = Damage::Crit(90.0, "Headshot")
    print(d1, "->", describe(d1))
    print(d2, "->", describe(d2))
    print(d3, "->", describe(d3))
    print("eq:", d2 == Damage::Hit(25.5), d2 == Damage::Hit(10.0), d1 == Damage::Blocked)
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "tagged_enum_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("Damage::Blocked -> blocked\n") != std::string::npos);
    REQUIRE(vm_out.find("Damage::Hit(25.5) -> hit:25.5\n") != std::string::npos);
    REQUIRE(vm_out.find("Damage::Crit(90, Headshot) -> crit:Headshot:90\n") != std::string::npos);
    REQUIRE(vm_out.find("eq: true false true\n") != std::string::npos);
}

TEST_CASE("Verse <suspends> (sleep, race, sync, rush, branch, defer, await) matches across VM and Native C++23", "[tier2][concurrency][native]") {
    const std::string code = R"NOX(
component Beacon {
    signal ping(code: int)
}

func race_demo(log: [string]) <suspends> {
    race {
        {
            log.push("slow_start")
            defer log.push("slow_cancelled")
            sleep(2.0)
            log.push("slow_never")
        }
        {
            sleep(0.5)
            log.push("fast_wins")
        }
    }
    log.push("after_race")
}

func rush_and_branch_demo(log: [string]) <suspends> {
    branch {
        log.push("bg_start")
        defer log.push("bg_scoped_cancel")
        sleep(5.0)
        log.push("bg_never")
    }
    rush {
        {
            sleep(0.5)
            log.push("rush_first")
        }
        {
            sleep(1.0)
            log.push("rush_second_still_runs")
        }
    }
    log.push("after_rush")
    sleep(1.0)
    log.push("scope_exit")
}

func sync_and_signal_demo(log: [string]) <suspends> {
    let b = Beacon()
    sync {
        {
            let v = await b.ping
            log.push("got_ping:" + str(v))
        }
        {
            sleep(0.5)
            b.ping.emit(77)
        }
    }
    log.push("after_sync")
}

func main() <suspends> {
    let log: [string] = []
    race_demo(log)
    print("race:", log)

    log.clear()
    rush_and_branch_demo(log)
    print("rush_branch:", log)

    log.clear()
    sync_and_signal_demo(log)
    print("sync_sig:", log)
}
)NOX";

    const std::string vm_out = run_vm_source(code, /*tick_until_idle=*/true);
    const std::string native_out = run_native_source(code, "native_suspends_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("race: [slow_start, fast_wins, slow_cancelled, after_race]\n") != std::string::npos);
    REQUIRE(vm_out.find("rush_branch: [bg_start, rush_first, after_rush, rush_second_still_runs, scope_exit, bg_scoped_cancel]\n") != std::string::npos);
    REQUIRE(vm_out.find("sync_sig: [got_ping:77, after_sync]\n") != std::string::npos);
}
