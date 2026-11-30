#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <istream>
#include <memory>
#include <vector>

namespace gabriela {

// Checks the binary framing used by the translator and returns words aligned for Vulkan.
// The caller still relies on the driver or spirv-val for instruction and capability validation.
template<class Read>
inline std::vector<std::uint32_t> read_spirv_words(std::size_t byte_count, const Read& read) {
    constexpr std::size_t word_bytes = sizeof(std::uint32_t);
    if (byte_count < 5 * word_bytes || byte_count % word_bytes) return {};

    std::uint32_t magic = 0;
    if (!read(&magic, word_bytes) || magic != 0x07230203) return {};

    std::vector<std::uint32_t> words(byte_count / word_bytes);
    words.front() = magic;
    if (!read(words.data() + 1, byte_count - word_bytes)) return {};
    return words;
}

inline std::vector<std::uint32_t> read_spirv_words(std::istream& input, std::streamoff byte_count) {
    if (byte_count < 0 || !input.seekg(0)) return {};
    return read_spirv_words(static_cast<std::size_t>(byte_count), [&input](void* to, std::size_t count) {
        return bool(input.read(static_cast<char*>(to), static_cast<std::streamsize>(count)));
    });
}

inline std::vector<std::uint32_t> read_spirv_file(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > SIZE_MAX) return {};
#ifdef _WIN32
    std::FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0) return {};
#else
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return {};
#endif
    const std::unique_ptr<std::FILE, decltype(&std::fclose)> input(file, &std::fclose);
    // MSVC's filebuf serves bulk reads through its small CRT buffer. fread can read directly into the word array.
    return read_spirv_words(static_cast<std::size_t>(size), [file](void* to, std::size_t count) {
        return std::fread(to, 1, count, file) == count;
    });
}

}  // namespace gabriela
