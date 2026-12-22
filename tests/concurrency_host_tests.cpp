#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

nox::CompiledModule compile_with_host(
    std::string code,
    const nox::HostRegistry* host = nullptr
) {
    nox::SourceFile source("step5_test.noxl", std::move(code));
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    const auto tokens = lexer.tokenize();
    REQUIRE_FALSE(diag.has_errors());

    nox::Parser parser(source, tokens, diag);
    const auto program = parser.parse_program();
    REQUIRE_FALSE(diag.has_errors());

    nox::TypeChecker checker;
    if (host) {
        checker.register_host(*host);
    }
    REQUIRE(checker.check(program, diag));

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());
    return std::move(*mod);
}

} // namespace

TEST_CASE("Engine-agnostic HostRegistry binds C++ functions with full type checking", "[vm][host]") {
    std::vector<std::string> played_sounds;
    int total_score = 0;

    nox::HostRegistry host;
    host.bind("play_sound", {"string", "float"}, "void",
        [&](nox::VM&, std::span<const nox::VMValue> args) {
            played_sounds.push_back(args[0].to_string() + "@" + args[1].to_string());
            return nox::VMValue{};
        });
    host.bind("add_score", {"int"}, "int",
        [&](nox::VM&, std::span<const nox::VMValue> args) {
            total_score += static_cast<int>(args[0].as_int());
            return nox::VMValue{static_cast<std::int64_t>(total_score)};
        });

    auto mod = compile_with_host(
        "func main() {\n"
        "    play_sound(\"explosion.wav\", 0.8)\n"
        "    let s1 = add_score(100)\n"
        "    let s2 = add_score(50)\n"
        "    print(s1, s2)\n"
        "}\n",
        &host
    );

    std::ostringstream out;
    nox::VM vm(out);
    vm.register_host(host);
    vm.load(std::move(mod));
    REQUIRE(vm.run().has_value());

    REQUIRE(played_sounds.size() == 1u);
    REQUIRE(played_sounds[0] == "explosion.wav@0.8");
    REQUIRE(total_score == 150);
    REQUIRE(out.str() == "100 150\n");

    // Static type checker must reject mismatched host argument types
    nox::SourceFile bad_src("bad_host.noxl", "play_sound(123, 0.5)");
    nox::DiagnosticEngine diag;
    nox::Lexer lex(bad_src, diag);
    auto toks = lex.tokenize();
    nox::Parser parser(bad_src, toks, diag);
    auto prog = parser.parse_program();
    nox::TypeChecker checker;
    checker.register_host(host);
    REQUIRE_FALSE(checker.check(prog, diag));
    REQUIRE(diag.format_all(bad_src).find("argument 1 of `play_sound` expects `string`, got `int`") != std::string::npos);
}

TEST_CASE("Editor inspector API reads @export fields and mutates live component state", "[vm][reflection]") {
    auto mod = compile_with_host(
        "component Enemy {\n"
        "    @export var speed: float = 3.5\n"
        "    @export var label: string = \"Goblin\"\n"
        "    var internal_id: int = 99\n"
        "    func describe() -> string {\n"
        "        self.label + \":\" + str(self.speed)\n"
        "    }\n"
        "}\n"
        "var enemy = Enemy()\n"
        "func get_desc() -> string { enemy.describe() }\n"
    );

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(mod));
    REQUIRE(vm.run().has_value());

    auto global_enemy = vm.get_global("enemy");
    REQUIRE(global_enemy.has_value());
    REQUIRE(global_enemy->is_instance());
    auto* inst = static_cast<nox::ObjInstance*>(global_enemy->as_obj());

    const auto exports = vm.get_exported_fields(inst);
    REQUIRE(exports.size() == 2u);
    REQUIRE(exports[0].name == "speed");
    REQUIRE(exports[0].type_name == "float");
    REQUIRE(exports[0].value.to_string() == "3.5");
    REQUIRE(exports[1].name == "label");
    REQUIRE(exports[1].value.to_string() == "Goblin");

    // Editor tweaks `@export` field live -> script sees new value immediately
    REQUIRE(vm.set_field(inst, "speed", nox::VMValue{8.25}));
    auto desc = vm.call("get_desc");
    REQUIRE(desc.has_value());
    REQUIRE(desc->to_string() == "Goblin:8.25");
}

TEST_CASE("First-class signals work bidirectionally between NoxLang scripts and C++ hosts", "[vm][signals]") {
    auto mod = compile_with_host(
        "component Door {\n"
        "    signal on_opened(who: string)\n"
        "    signal on_locked()\n"
        "    func open(who: string) {\n"
        "        self.on_opened.emit(who)\n"
        "    }\n"
        "    func wait_for_lock() <suspends> {\n"
        "        await self.on_locked\n"
        "        print(\"door locked!\")\n"
        "    }\n"
        "}\n"
        "var door = Door()\n"
        "func trigger_open() { door.open(\"Aria\") }\n"
        "func start_watcher() { spawn door.wait_for_lock() }\n"
    );

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(mod));
    REQUIRE(vm.run().has_value());

    auto* door = static_cast<nox::ObjInstance*>(vm.get_global("door")->as_obj());

    // 1. NoxLang emits signal -> C++ host listener receives it
    std::string received_who;
    vm.on_signal(door, "on_opened", [&](nox::VM&, std::span<const nox::VMValue> args) {
        REQUIRE(args.size() == 1u);
        received_who = args[0].to_string();
    });
    REQUIRE(vm.call("trigger_open").has_value());
    REQUIRE(received_who == "Aria");

    // 2. NoxLang awaits signal -> C++ host emits signal -> suspended fiber resumes!
    REQUIRE(vm.call("start_watcher").has_value());
    REQUIRE(vm.active_fiber_count() == 1u);
    REQUIRE(out.str().empty());

    vm.emit_signal(door, "on_locked");
    auto rem = vm.tick(0.0);
    REQUIRE(rem.has_value());
    REQUIRE(*rem == 0u);
    REQUIRE(out.str() == "door locked!\n");
}

TEST_CASE("TypeChecker enforces Verse <suspends> effect rules at compile time", "[sema][suspends]") {
    auto check_fails = [](std::string code, std::string_view expected_substr) {
        nox::SourceFile src("bad_suspends.noxl", std::move(code));
        nox::DiagnosticEngine diag;
        nox::Lexer lex(src, diag);
        auto toks = lex.tokenize();
        nox::Parser parser(src, toks, diag);
        auto prog = parser.parse_program();
        nox::TypeChecker checker;
        REQUIRE_FALSE(checker.check(prog, diag));
        REQUIRE(diag.format_all(src).find(expected_substr) != std::string::npos);
    };

    check_fails("func normal() { sleep(1.0) }", "`sleep` has `<suspends>` effect");
    check_fails(
        "func slow() <suspends> { sleep(1.0) }\n"
        "func normal() { slow() }\n",
        "function `slow` has `<suspends>` effect"
    );
    check_fails(
        "func normal() { race { print(\"a\") } }",
        "`race` can only be used inside a `<suspends>` function"
    );
}

TEST_CASE("Verse race cancels losing infinite branches and sync waits for all branches", "[vm][concurrency]") {
    SECTION("race cancels losing infinite loop when signal fires") {
        auto mod = compile_with_host(
            "component Bot {\n"
            "    var ticks: int = 0\n"
            "    signal stop()\n"
            "    func loop_forever() <suspends> {\n"
            "        loop {\n"
            "            sleep(0.5)\n"
            "            self.ticks += 1\n"
            "        }\n"
            "    }\n"
            "    func run_bot() <suspends> {\n"
            "        race {\n"
            "            self.loop_forever()\n"
            "            await self.stop\n"
            "        }\n"
            "        print(\"stopped at\", self.ticks)\n"
            "    }\n"
            "}\n"
            "var bot = Bot()\n"
            "func start() { spawn bot.run_bot() }\n"
        );

        std::ostringstream out;
        nox::VM vm(out);
        vm.load(std::move(mod));
        REQUIRE(vm.run().has_value());
        REQUIRE(vm.call("start").has_value());

        // Advance 1.2s -> loop_forever increments ticks twice (at 0.5s and 1.0s)
        REQUIRE(vm.tick(0.6).has_value());
        REQUIRE(vm.tick(0.6).has_value());
        auto* bot = static_cast<nox::ObjInstance*>(vm.get_global("bot")->as_obj());
        REQUIRE(vm.get_field(bot, "ticks")->to_string() == "2");
        REQUIRE(vm.active_fiber_count() > 0u);

        // Emit stop signal -> `race` completes and CANCELS loop_forever!
        vm.emit_signal(bot, "stop");
        auto rem = vm.tick(0.0);
        REQUIRE(rem.has_value());
        REQUIRE(*rem == 0u);
        REQUIRE(out.str() == "stopped at 2\n");

        // Further ticks must NOT increment ticks (cancelled branch is truly dead!)
        REQUIRE(vm.tick(5.0).has_value());
        REQUIRE(vm.get_field(bot, "ticks")->to_string() == "2");
    }

    SECTION("sync waits until all branches finish") {
        auto mod = compile_with_host(
            "func step_a() <suspends> { sleep(0.5); print(\"A\") }\n"
            "func step_b() <suspends> { sleep(1.5); print(\"B\") }\n"
            "func both() <suspends> {\n"
            "    sync {\n"
            "        step_a()\n"
            "        step_b()\n"
            "    }\n"
            "    print(\"DONE\")\n"
            "}\n"
            "func start() { spawn both() }\n"
        );

        std::ostringstream out;
        nox::VM vm(out);
        vm.load(std::move(mod));
        REQUIRE(vm.run().has_value());
        REQUIRE(vm.call("start").has_value());

        REQUIRE(*vm.tick(0.6) > 0u);
        REQUIRE(out.str() == "A\n");

        REQUIRE(*vm.tick(0.5) > 0u);
        REQUIRE(out.str() == "A\n");

        REQUIRE(*vm.tick(0.5) == 0u);
        REQUIRE(out.str() == "A\nB\nDONE\n");
    }

    SECTION("GC preserves objects rooted on suspended fiber stacks") {
        auto mod = compile_with_host(
            "class Payload { var msg: string = \"kept\" }\n"
            "func hold_across_sleep() <suspends> {\n"
            "    let p = Payload(\"still_alive\")\n"
            "    sleep(1.0)\n"
            "    print(p.msg)\n"
            "}\n"
            "func start() { spawn hold_across_sleep() }\n"
        );

        std::ostringstream out;
        nox::VM vm(out);
        vm.load(std::move(mod));
        REQUIRE(vm.run().has_value());
        REQUIRE(vm.call("start").has_value());

        // Force GC while `hold_across_sleep` is suspended with `p` only on its fiber stack!
        (void)vm.collect_garbage();
        REQUIRE(vm.gc_stats().live_objects >= 2u);

        REQUIRE(*vm.tick(1.0) == 0u);
        REQUIRE(out.str() == "still_alive\n");

        // Now that the fiber completed, GC frees `p` and its string cleanly!
        REQUIRE(vm.collect_garbage() >= 2u);
        REQUIRE(vm.gc_stats().live_objects == 0u);
    }
}

TEST_CASE("Example script guard_sim.noxl runs sync, spawn, race, and signals end-to-end", "[examples][concurrency]") {
    std::ifstream f(std::string(NOX_SOURCE_DIR) + "/examples/guard_sim.noxl", std::ios::binary);
    REQUIRE(f.good());
    std::ostringstream ss;
    ss << f.rdbuf();

    auto mod = compile_with_host(ss.str());
    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(mod));
    REQUIRE(vm.run().has_value());

    int ticks = 0;
    while (vm.active_fiber_count() > 0 && ticks++ < 1000) {
        REQUIRE(vm.tick(0.1).has_value());
    }
    REQUIRE(vm.active_fiber_count() == 0u);

    const std::string text = out.str();
    REQUIRE(text.find("Finished: Load NavMesh") != std::string::npos);
    REQUIRE(text.find("Finished: Spawn Enemies") != std::string::npos);
    REQUIRE(text.find("All systems ready!") != std::string::npos);
    REQUIRE(text.find("Sentinel-01 patrolling step 1") != std::string::npos);
    REQUIRE(text.find("Sentinel-01 patrolling step 2") != std::string::npos);
    REQUIRE(text.find("Sentinel-01 ALERT: Footsteps detected in corridor!") != std::string::npos);
    REQUIRE(text.find("Sentinel-01 switched to combat mode after 2 patrol steps!") != std::string::npos);
}
