#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace rt::xapu {

struct ConnectParams {
    std::uint32_t process, streams, commands_per_stream, memory_bytes, frames_per_output, options;
};
struct ConnectInfo {
    void* memory;
    HANDLE event;
};

inline constexpr std::uint32_t decode_opus = 1;
inline constexpr std::uint32_t planar_output = 4;
inline constexpr std::uint32_t result_event = 8;
inline constexpr std::uint32_t signal_result = 1;

enum CommandType : std::uint32_t { Activate = 1, Deactivate, Process, Notify, Reset };

#pragma pack(push, 1)
struct Command {
    std::uint32_t type, stream, sequence, options;
    std::uint64_t context;
};
struct ActivateCommand {
    Command id;
    std::uint32_t channels;
};
struct ProcessCommand {
    Command id;
    float pitch_ramp, target_pitch;
    std::uint32_t first_frame, frame_count, input_bytes;
    const unsigned char* input;
    std::uint32_t output_capacity;
    unsigned char* output;
};
struct Result {
    Command id;
    std::uint32_t state;
    std::uint64_t state_data, time_us;
    HRESULT error;
    std::uint32_t frames, output_bytes;
    unsigned char* output;
    float pitch;
    std::uint32_t input_bytes;
    const unsigned char* input;
};
#pragma pack(pop)

static_assert(sizeof(ConnectParams) == 24 && sizeof(ConnectInfo) == 16);
static_assert(sizeof(Command) == 24 && offsetof(ActivateCommand, channels) == 0x18);
static_assert(sizeof(ProcessCommand) == 64 && offsetof(ProcessCommand, input) == 0x2c &&
              offsetof(ProcessCommand, output) == 0x38);
static_assert(sizeof(Result) == 0x50 && offsetof(Result, output_bytes) == 0x34);

}  // namespace rt::xapu
