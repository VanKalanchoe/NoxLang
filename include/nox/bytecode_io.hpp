#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "nox/bytecode.hpp"

namespace nox {

inline constexpr std::uint32_t kNoxcFormatVersion = 3;

/// Serialize a compiled NoxLang bytecode module into a compact binary `.noxc` buffer.
[[nodiscard]] std::expected<std::vector<std::uint8_t>, std::string> serialize_module(
    const CompiledModule& module
);

/// Deserialize a binary `.noxc` buffer back into a `CompiledModule` ready for `VM::load`.
[[nodiscard]] std::expected<CompiledModule, std::string> deserialize_module(
    std::span<const std::uint8_t> bytes
);

/// Save a `CompiledModule` to disk as a `.noxc` binary bytecode cache file.
[[nodiscard]] std::expected<void, std::string> save_module_file(
    const std::filesystem::path& path,
    const CompiledModule& module
);

/// Load a `.noxc` binary bytecode cache file from disk.
[[nodiscard]] std::expected<CompiledModule, std::string> load_module_file(
    const std::filesystem::path& path
);

} // namespace nox
