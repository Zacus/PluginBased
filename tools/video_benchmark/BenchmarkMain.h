#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace media_benchmark {

// Each tool provides its own entry point. Arguments are UTF-8 on Windows.
int run(int argc, char** argv);
[[nodiscard]] std::filesystem::path pathFromUtf8(std::string_view value);
[[nodiscard]] std::string pathToUtf8(const std::filesystem::path& path);

} // namespace media_benchmark
