#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string run_native_example(const std::filesystem::path& noxl_path, const std::string& tag) {
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(noxl_path, diag);
    REQUIRE(loaded.has_value());

    nox::TypeChecker checker;
    REQUIRE(checker.check(loaded->program, diag));

    nox::CppCodegen codegen;
    auto cpp = codegen.generate(loaded->program, diag);
    REQUIRE(cpp.has_value());

    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_native_tests";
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
    return ss.str();
}

} // namespace

TEST_CASE("CppCodegen compiles combat_sim.noxl and modules_and_match.noxl to fast native binaries", "[native][codegen]") {
    const auto examples_dir = std::filesystem::path(NOX_SOURCE_DIR) / "examples";

    const std::string combat_out = run_native_example(examples_dir / "combat_sim.noxl", "combat_sim_native");
    REQUIRE(combat_out.find("origin: Vec3(x: 1, y: 2, z: 3) length_sq: 14") != std::string::npos);
    REQUIRE(combat_out.find("moved:  Vec3(x: 10, y: 2, z: 3) sum: Vec3(x: 1, y: 5, z: 3)") != std::string::npos);
    REQUIRE(combat_out.find("hero after damage: Hero { name: Aria, health: 75, mana: 50, max_health: 100 }") != std::string::npos);
    REQUIRE(combat_out.find("Cast fireball! Remaining mana: 20") != std::string::npos);
    REQUIRE(combat_out.find("Not enough mana for ultimate! Current mana: 20") != std::string::npos);
    REQUIRE(combat_out.find("safe_div(10, 0) fallback: -1") != std::string::npos);

    const std::string mod_out = run_native_example(examples_dir / "modules_and_match.noxl", "modules_match_native");
    REQUIRE(mod_out.find("Vec2 length_sq: 25") != std::string::npos);
    REQUIRE(mod_out.find("scores: [15, 20, 30, 40] count: 4 sum: 105") != std::string::npos);
    REQUIRE(mod_out.find("sum(1..6): 15") != std::string::npos);
    REQUIRE(mod_out.find("AIState::Chase -> speed: 7.5") != std::string::npos);
}
