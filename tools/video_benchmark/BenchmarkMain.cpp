#include "BenchmarkMain.h"

#include <vector>

namespace media_benchmark {

std::filesystem::path pathFromUtf8(std::string_view value)
{
    return std::u8string(value.begin(), value.end());
}

std::string pathToUtf8(const std::filesystem::path& path)
{
    const auto bytes = path.u8string();
    return { bytes.begin(), bytes.end() };
}

} // namespace media_benchmark

#if defined(_WIN32)
// The CRT's narrow argv can already have lost characters outside the active code page.
int wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> arguments;
    arguments.reserve(argc);
    std::vector<char*> utf8Argv(argc + 1, nullptr);
    for (int i = 0; i < argc; ++i) {
        arguments.push_back(media_benchmark::pathToUtf8(argv[i]));
        utf8Argv[i] = arguments.back().data();
    }
    return media_benchmark::run(argc, utf8Argv.data());
}
#else
int main(int argc, char** argv)
{
    return media_benchmark::run(argc, argv);
}
#endif
