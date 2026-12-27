/* SPDX-License-Identifier: MIT */
#include "input.hpp"
#include "spirv_file.hpp"

#include <cerrno>
#include <cstdlib>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <system_error>

extern char** environ;

namespace piano::a830 {
namespace {
namespace fs = std::filesystem;

std::vector<std::byte> read_air(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto bytes = file.tellg();
    if (bytes <= 0)
        throw std::runtime_error("cannot read AIR data from " + path.string());

    std::vector<std::byte> input(static_cast<size_t>(bytes));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(input.data()), bytes))
        throw std::runtime_error("cannot read AIR data from " + path.string());
    return input;
}

struct TempDirectory {
    TempDirectory()
    {
        auto pattern = (fs::temp_directory_path() / "piano-metal.XXXXXXXX").string();
        if (!mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "create Metal build directory");
        path = std::move(pattern);
    }
    ~TempDirectory()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    fs::path path;
};

void run_xcrun(std::vector<std::string> command)
{
    std::vector<char*> argv;
    for (auto& arg : command)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    pid_t process;
    const auto error = posix_spawn(&process, "/usr/bin/xcrun", nullptr, nullptr, argv.data(), environ);
    if (error)
        throw std::system_error(error, std::generic_category(), "launch xcrun " + command[3]);
    int status = 0;
    pid_t result;
    do {
        result = waitpid(process, &status, 0);
    } while (result < 0 && errno == EINTR);
    if (result < 0)
        throw std::system_error(errno, std::generic_category(), "wait for xcrun " + command[3]);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("xcrun " + command[3] + " failed");
}

} // namespace

Pipeline compile_file(Engine& engine, const fs::path& path, std::string_view entry, Size threads,
                      std::vector<uint32_t>* translated_spirv, bool full_threadgroups)
{
    const auto compile_air = [&](const std::vector<std::byte>& air) {
        return engine.compile_linked_air(air, entry, threads, {}, {}, translated_spirv, full_threadgroups);
    };
    const auto extension = path.extension();
    if (extension == ".spv") {
        auto words = read_spirv(path);
        auto pipeline = engine.compile(words, entry);
        if (translated_spirv)
            *translated_spirv = std::move(words);
        return pipeline;
    }
    if (extension == ".air" || extension == ".metallib")
        return compile_air(read_air(path));
    if (extension != ".metal")
        throw std::invalid_argument("expected .metal, .metallib, .air or .spv input");

    TempDirectory scratch;
    const auto air = (scratch.path / "input.air").string();
    const auto library = (scratch.path / "input.metallib").string();
    run_xcrun({"xcrun", "-sdk", "macosx", "metal", "-std=metal3.1", "-mmacosx-version-min=14.0",
               "-fno-fast-math", "-c", fs::absolute(path).string(), "-o", air});
    run_xcrun({"xcrun", "-sdk", "macosx", "metallib", air, "-o", library});
    return compile_air(read_air(library));
}

fs::path executable_directory()
{
    uint32_t bytes = 0;
    _NSGetExecutablePath(nullptr, &bytes);
    std::vector<char> path(bytes);
    if (_NSGetExecutablePath(path.data(), &bytes) != 0)
        throw std::runtime_error("cannot resolve the fixture directory");
    return fs::canonical(path.data()).parent_path();
}

} // namespace piano::a830
