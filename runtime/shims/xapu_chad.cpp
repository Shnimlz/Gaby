// xapu.dll gives the title a shared packet/PCM buffer and a command-result queue. The Opus decoder runs on the
// caller's CPU. The title reads the completed PCM and owns mixing and playback. chad.dll's DSP connection still
// supplies status and stream memory; its processing commands are unmeasured.
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <vector>

#ifdef GABRIELA_XAPU_OPUS
#include <opus.h>
#endif

#include "shims.h"
#include "startup_trace.h"
#include "xapu_abi.h"

namespace {

using namespace rt::xapu;

constexpr unsigned kMaxStreams = 512;
constexpr unsigned kMaxCommandsPerStream = 16;
constexpr unsigned kMaxSharedBytes = 64u << 20;
constexpr HRESULT kNoResults = static_cast<HRESULT>(0x8ac81001u);
constexpr HRESULT kQueueFull = static_cast<HRESULT>(0x8ac81000u);
constexpr HRESULT kInvalidCommand = static_cast<HRESULT>(0x8ac81002u);
constexpr HRESULT kInvalidStream = static_cast<HRESULT>(0x8ac81003u);
constexpr HRESULT kAlreadyActive = static_cast<HRESULT>(0x8ac81005u);
#ifdef GABRIELA_XAPU_OPUS
constexpr int kMaxOpusFrames = 5760;  // 120 ms at 48 kHz
constexpr HRESULT kBadPacket = static_cast<HRESULT>(0x8ac81008u);
#endif

struct Stream {
    unsigned queued = 0;
    unsigned channels = 0;
#ifdef GABRIELA_XAPU_OPUS
    OpusDecoder* decoder = nullptr;
    ~Stream() { if (decoder) opus_decoder_destroy(decoder); }
    Stream() = default;
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
#endif
};

struct ApuConnection {
    const ConnectParams params;
    void* buffer = nullptr;
    HANDLE event = nullptr;
    std::mutex mutex;
    std::vector<Stream> streams;
    std::deque<Result> results;
    uint32_t enqueued = 0, dequeued = 0;
#ifdef GABRIELA_XAPU_OPUS
    std::array<float, kMaxOpusFrames * 2> pcm;
    uint64_t decoded = 0;
#endif

    explicit ApuConnection(const ConnectParams& config) : params(config), streams(config.streams) {}
    ~ApuConnection() {
        if (event) CloseHandle(event);
        if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
    }

    bool contains(const void* pointer, size_t size) const {
        const auto p = reinterpret_cast<uintptr_t>(pointer), base = reinterpret_cast<uintptr_t>(buffer);
        if (p < base || p - base > params.memory_bytes) return false;
        return size <= params.memory_bytes - (p - base);
    }
};

struct DspConnection {
    uint8_t status[256];
    uint8_t stream[256];
};

// gta6rt --trace FILE: the first call of each function and the first XApuEnqueueCommand of each command type, with
// the caller, so the first boot shows what the title sends without a line per call.
void note(const char* api, uint64_t value, const void* caller) {
    if (!rt::startup_trace::enabled()) return;
    static std::mutex mutex;
    static std::set<std::pair<std::string, uint64_t>> seen;
    {
        const std::lock_guard lock(mutex);
        if (!seen.insert({api, value}).second) return;
    }
    rt::startup_trace::event(
        "audio_queue", std::string("\"api\":") + rt::startup_trace::quote(api) +
                           ",\"value\":" + rt::startup_trace::quote(rt::startup_trace::hex(value)) + ",\"caller\":" +
                           rt::startup_trace::quote(rt::startup_trace::where(reinterpret_cast<uint64_t>(caller))));
}

HRESULT __stdcall XApuConnect(const ConnectParams* config, ConnectInfo* info, void** handle) {
    note("XApuConnect", 0, _ReturnAddress());
    if (!handle) return E_INVALIDARG;
    *handle = nullptr;
    if (!config || !info) return E_INVALIDARG;
    *info = {};
    if (config->process != decode_opus) return E_NOTIMPL;
    if (!config->streams || config->streams > kMaxStreams || !config->commands_per_stream ||
        config->commands_per_stream > kMaxCommandsPerStream ||
        !config->memory_bytes || config->memory_bytes > kMaxSharedBytes)
        return E_INVALIDARG;

    ApuConnection* c = nullptr;
    try {
        c = new ApuConnection(*config);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    c->buffer = VirtualAlloc(nullptr, config->memory_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (c->buffer && (config->options & result_event)) c->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!c->buffer || ((config->options & result_event) && !c->event)) {
        delete c;
        return E_OUTOFMEMORY;
    }
    *info = {c->buffer, c->event};
    *handle = c;
    std::fprintf(stderr, "[rt] xapu: Opus connection streams=%u commands_per_stream=%u bytes=%u frames=%u options=0x%x\n",
                 config->streams, config->commands_per_stream, config->memory_bytes, config->frames_per_output,
                 config->options);
    return S_OK;
}

HRESULT __stdcall XApuDisconnect(void* handle) {
    note("XApuDisconnect", 0, _ReturnAddress());
    auto* c = static_cast<ApuConnection*>(handle);
    if (!c) return E_INVALIDARG;
    delete c;
    return S_OK;
}

HRESULT activate_stream(Stream& stream, unsigned channels) {
    if (stream.channels) return kAlreadyActive;
    if (channels != 1 && channels != 2) return E_INVALIDARG;
#ifdef GABRIELA_XAPU_OPUS
    int error = OPUS_OK;
    stream.decoder = opus_decoder_create(48000, static_cast<int>(channels), &error);
    if (!stream.decoder) return error == OPUS_ALLOC_FAIL ? E_OUTOFMEMORY : E_FAIL;
    stream.channels = channels;
    return S_OK;
#else
    return E_NOTIMPL;
#endif
}

HRESULT decode_packet(ApuConnection& c, const Stream& stream, const ProcessCommand& command, Result& result) {
    result.input = command.input;
    result.input_bytes = command.input_bytes;
    result.output = command.output;
    if (!command.input_bytes || !command.output_capacity ||
        !c.contains(command.input, command.input_bytes) || !c.contains(command.output, command.output_capacity))
        return E_INVALIDARG;
    if (!stream.channels) return kInvalidStream;
#ifdef GABRIELA_XAPU_OPUS
    const int decoded = opus_decode_float(stream.decoder, command.input, static_cast<opus_int32>(command.input_bytes),
                                          c.pcm.data(), kMaxOpusFrames, 0);
    if (decoded < 0) return kBadPacket;
    const unsigned first = std::min(command.first_frame, static_cast<unsigned>(decoded));
    const unsigned wanted = command.frame_count ? command.frame_count : c.params.frames_per_output;
    const unsigned capacity = command.output_capacity / (stream.channels * sizeof(float));
    unsigned frames = std::min(static_cast<unsigned>(decoded) - first, capacity);
    if (wanted) frames = std::min(frames, wanted);
    const float* samples = c.pcm.data() + first * stream.channels;
    const size_t bytes = frames * stream.channels * sizeof(float);
    // Some destinations are unaligned. Copy each sample by bytes when separating stereo channels.
    if ((c.params.options & planar_output) && stream.channels == 2) {
        for (unsigned i = 0; i < frames; ++i) {
            std::memcpy(command.output + i * sizeof(float), samples + 2 * i, sizeof(float));
            std::memcpy(command.output + (frames + i) * sizeof(float), samples + 2 * i + 1, sizeof(float));
        }
    } else {
        std::memcpy(command.output, samples, bytes);
    }
    result.frames = frames;
    result.output_bytes = static_cast<uint32_t>(bytes);
    result.state = frames ? 3 : 2;  // output ready and/or more input wanted
    ++c.decoded;
    static const bool trace_pcm = std::getenv("GABRIELA_TRACE_AUDIO") != nullptr;
    if (trace_pcm && c.decoded <= 16) {
        float peak = 0;
        for (size_t i = 0; i < frames * stream.channels; ++i)
            peak = std::max(peak, std::abs(samples[i]));
        std::fprintf(stderr, "[rt] audio trace: Opus packet=%llu frames=%u channels=%u peak=%g\n",
                     static_cast<unsigned long long>(c.decoded), frames, stream.channels,
                     static_cast<double>(peak));
    }
    if (c.decoded == 1 || c.decoded % 1000 == 0)
        std::fprintf(stderr, "[rt] xapu: decoded Opus packets=%llu last_frames=%u channels=%u\n",
                     static_cast<unsigned long long>(c.decoded), frames, stream.channels);
    return S_OK;
#else
    return E_NOTIMPL;
#endif
}

HRESULT __stdcall XApuEnqueueCommand(void* handle, const Command* command, uint32_t* total) {
    note("XApuEnqueueCommand", command ? command->type : ~0ull, _ReturnAddress());
    auto* c = static_cast<ApuConnection*>(handle);
    if (!c || !command) return E_INVALIDARG;
    const Command id = *command;
    if (id.type < Activate || id.type > Reset) return kInvalidCommand;
    const std::lock_guard lock(c->mutex);
    if (id.stream >= c->streams.size()) return kInvalidStream;
    Stream& stream = c->streams[id.stream];
    if (stream.queued >= c->params.commands_per_stream) return kQueueFull;
    try {
        c->results.emplace_back();  // reserve the result before modifying the decoder's state
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    Result& result = c->results.back();
    result.id = id;
    result.pitch = 1.0f;
    switch (id.type) {
    case Activate:
        result.error = activate_stream(stream, reinterpret_cast<const ActivateCommand*>(command)->channels);
        break;
    case Deactivate:
#ifdef GABRIELA_XAPU_OPUS
        if (stream.decoder) opus_decoder_destroy(stream.decoder);
        stream.decoder = nullptr;
#endif
        stream.channels = 0;
        break;
    case Process:
        result.error = decode_packet(*c, stream, *reinterpret_cast<const ProcessCommand*>(command), result);
        break;
    case Reset:
#ifdef GABRIELA_XAPU_OPUS
        if (stream.decoder && opus_decoder_ctl(stream.decoder, OPUS_RESET_STATE) != OPUS_OK) result.error = E_FAIL;
#endif
        break;
    case Notify:
        break;
    }
    ++stream.queued;
    ++c->enqueued;
    if (total) *total = c->enqueued;
    if ((id.options & signal_result) && c->event) SetEvent(c->event);
    return S_OK;
}

uint32_t __stdcall XApuGetResultCount(void* handle, uint32_t* total) {
    note("XApuGetResultCount", 0, _ReturnAddress());
    auto* c = static_cast<ApuConnection*>(handle);
    if (!c) return 0;
    const std::lock_guard lock(c->mutex);
    if (total) *total = c->dequeued;
    return static_cast<uint32_t>(c->results.size());
}

HRESULT __stdcall XApuDequeueResult(void* handle, Result* result) {
    note("XApuDequeueResult", 0, _ReturnAddress());
    auto* c = static_cast<ApuConnection*>(handle);
    if (!c || !result) return E_INVALIDARG;
    const std::lock_guard lock(c->mutex);
    if (c->results.empty()) return kNoResults;
    const Result& entry = c->results.front();
    --c->streams[entry.id.stream].queued;
    ++c->dequeued;
    std::memcpy(result, &entry, sizeof(entry));
    c->results.pop_front();
    return S_OK;
}

HRESULT __stdcall XDspConnectWithMaximumStreamLimit(void* buffer, uint32_t a, uint32_t b, uint32_t max_streams,
                                                    uint32_t flags, void** handle) {
    note("XDspConnectWithMaximumStreamLimit", max_streams, _ReturnAddress());
    (void)buffer;
    (void)a;
    (void)b;
    (void)flags;
    if (!handle) return E_INVALIDARG;
    *handle = new (std::nothrow) DspConnection{};
    return *handle ? S_OK : E_OUTOFMEMORY;
}

HRESULT __stdcall XDspDisconnect(void* handle) {
    note("XDspDisconnect", 0, _ReturnAddress());
    delete static_cast<DspConnection*>(handle);
    return S_OK;
}

HRESULT __stdcall XDspActivate(void* handle, const void* description, void** status, void** stream) {
    note("XDspActivate", 0, _ReturnAddress());
    (void)description;
    auto* c = static_cast<DspConnection*>(handle);
    if (!c) return E_INVALIDARG;
    if (status) *status = c->status;
    if (stream) *stream = c->stream;
    return S_OK;
}

HRESULT __stdcall XDspDeactivate(void* handle, uint64_t, uint64_t, uint64_t) {
    note("XDspDeactivate", 0, _ReturnAddress());
    (void)handle;
    return S_OK;
}

// *id stays the 0 the title wrote, which the zeroed status block already reports as done.
HRESULT __stdcall XDspSubmitCommand(void*, void*, uint32_t*) {
    note("XDspSubmitCommand", 0, _ReturnAddress());
    return S_OK;
}

}  // namespace

SHIM_TABLE(xapu,
    {"xapu.dll", "XApuConnect", reinterpret_cast<void*>(&XApuConnect)},
    {"xapu.dll", "XApuDequeueResult", reinterpret_cast<void*>(&XApuDequeueResult)},
    {"xapu.dll", "XApuDisconnect", reinterpret_cast<void*>(&XApuDisconnect)},
    {"xapu.dll", "XApuEnqueueCommand", reinterpret_cast<void*>(&XApuEnqueueCommand)},
    {"xapu.dll", "XApuGetResultCount", reinterpret_cast<void*>(&XApuGetResultCount)},
);

SHIM_TABLE(chad,
    {"chad.dll", "XDspActivate", reinterpret_cast<void*>(&XDspActivate)},
    {"chad.dll", "XDspConnectWithMaximumStreamLimit", reinterpret_cast<void*>(&XDspConnectWithMaximumStreamLimit)},
    {"chad.dll", "XDspDeactivate", reinterpret_cast<void*>(&XDspDeactivate)},
    {"chad.dll", "XDspDisconnect", reinterpret_cast<void*>(&XDspDisconnect)},
    {"chad.dll", "XDspSubmitCommand", reinterpret_cast<void*>(&XDspSubmitCommand)},
);
