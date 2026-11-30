// Check the registered xapu and chad shims. Audio packets are encoded from a synthetic tone in memory.
#include <windows.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "shims.h"
#include "xapu_abi.h"

#ifdef GABRIELA_XAPU_OPUS
#include <opus.h>
#endif

namespace {

using namespace rt::xapu;

using XApuConnectFn = HRESULT(__stdcall*)(const ConnectParams*, ConnectInfo*, void**);
using XApuDisconnectFn = HRESULT(__stdcall*)(void*);
using XApuEnqueueCommandFn = HRESULT(__stdcall*)(void*, const Command*, uint32_t*);
using XApuGetResultCountFn = uint32_t(__stdcall*)(void*, uint32_t*);
using XApuDequeueResultFn = HRESULT(__stdcall*)(void*, Result*);
using XDspConnectFn = HRESULT(__stdcall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t, void**);
using XDspActivateFn = HRESULT(__stdcall*)(void*, const void*, void**, void**);
using XDspDeactivateFn = HRESULT(__stdcall*)(void*, uint64_t, uint64_t, uint64_t);
using XDspDisconnectFn = HRESULT(__stdcall*)(void*);
using XDspSubmitCommandFn = HRESULT(__stdcall*)(void*, void*, uint32_t*);

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char* what) {
    ++g_checks;
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++g_failures;
}

template <typename T>
T get(const char* dll, const char* name) {
    void* fn = rt::shims::find(dll, name);
    check(fn != nullptr, name);
    return reinterpret_cast<T>(fn);
}

}  // namespace

int main() {
    std::printf("xapu_chad_test: registered xapu.dll and chad.dll shims\n");
    const auto connect = get<XApuConnectFn>("xapu.dll", "XApuConnect");
    const auto disconnect = get<XApuDisconnectFn>("xapu.dll", "XApuDisconnect");
    const auto enqueue = get<XApuEnqueueCommandFn>("xapu.dll", "XApuEnqueueCommand");
    const auto count = get<XApuGetResultCountFn>("xapu.dll", "XApuGetResultCount");
    const auto dequeue = get<XApuDequeueResultFn>("xapu.dll", "XApuDequeueResult");
    const auto dsp_connect = get<XDspConnectFn>("chad.dll", "XDspConnectWithMaximumStreamLimit");
    const auto dsp_activate = get<XDspActivateFn>("chad.dll", "XDspActivate");
    const auto dsp_deactivate = get<XDspDeactivateFn>("chad.dll", "XDspDeactivate");
    const auto dsp_disconnect = get<XDspDisconnectFn>("chad.dll", "XDspDisconnect");
    const auto dsp_submit = get<XDspSubmitCommandFn>("chad.dll", "XDspSubmitCommand");
    check(rt::shims::owns_dll("xapu.dll") && rt::shims::owns_dll("chad.dll"), "the shims own xapu.dll and chad.dll");
    if (g_failures) return 1;

    constexpr uint32_t kBytes = 0x14000 + 128 * 0x1e00;
    ConnectParams params{decode_opus, 128, 2, kBytes, 0, result_event | planar_output};
    ConnectInfo info{};
    void* apu = nullptr;
    check(connect(&params, &info, nullptr) == E_INVALIDARG, "a missing handle output is refused");
    check(SUCCEEDED(connect(&params, &info, &apu)) && apu && info.memory && info.event,
          "XApuConnect returns memory and the requested event");
    if (!apu || !info.memory || !info.event) return 1;

    auto* base = static_cast<unsigned char*>(info.memory);
    check(base[0] == 0 && base[kBytes - 1] == 0, "both ends of shared memory are zeroed");
    base[kBytes - 1] = 1;
    check(base[kBytes - 1] == 1, "the last shared byte is writable");

    constexpr uint64_t context = 0x1234567812345678ull;
    const ActivateCommand activate{{Activate, 5, 12, signal_result, context}, 2};
    const Command notify{Notify, 5, 13, 0, context};
    uint32_t submitted = 0, retired = 0;
    check(enqueue(apu, &activate.id, &submitted) == S_OK && submitted == 1, "activate queues its result");
    check(WaitForSingleObject(info.event, 0) == WAIT_OBJECT_0, "a command requesting an event signals it");
    check(enqueue(apu, &notify, &submitted) == S_OK && submitted == 2 && count(apu, &retired) == 2 && retired == 0,
          "the result queue counts submissions and dequeues separately");
    check(FAILED(enqueue(apu, &notify, nullptr)) && count(apu, nullptr) == 2, "the per-stream queue limit is enforced");
    Result result{};
    check(dequeue(apu, &result) == S_OK && result.id.type == Activate && result.id.stream == 5 &&
              result.id.sequence == 12 && result.id.context == context, "the result echoes the full command identity");
#ifdef GABRIELA_XAPU_OPUS
    check(result.error == S_OK, "activation creates a decoder");
#else
    check(result.error == E_NOTIMPL, "activation reports that Opus support is unavailable");
#endif
    check(dequeue(apu, &result) == S_OK && result.id.type == Notify && count(apu, &retired) == 0 && retired == 2,
          "results are dequeued in order");

#ifdef GABRIELA_XAPU_OPUS
    constexpr int kFrames = 960;
    std::array<float, 2 * kFrames> tone{};
    for (int i = 0; i < kFrames; ++i) {
        tone[2 * i] = 0.45f * std::sin(0.0576f * i);
        tone[2 * i + 1] = 0.23f * std::cos(0.126f * i);
    }
    int opus_error = 0;
    auto* encoder = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &opus_error);
    auto* decoder = opus_decoder_create(48000, 2, &opus_error);
    check(encoder && decoder, "create synthetic Opus encoder and reference decoder");
    if (!encoder || !decoder) return 1;
    const auto input_bytes = opus_encode_float(encoder, tone.data(), kFrames, base, 2048);
    std::array<float, 2 * kFrames> expected{};
    check(input_bytes > 0 && opus_decode_float(decoder, base, input_bytes, expected.data(), kFrames, 0) == kFrames,
          "the synthetic packet decodes to 960 frames");
    opus_encoder_destroy(encoder);
    opus_decoder_destroy(decoder);
    if (input_bytes <= 0) return 1;

    constexpr unsigned kFirst = 120, kKept = 400;
    constexpr size_t kOut = 2 * kKept * sizeof(float);
    auto* pcm = base + 4097;
    pcm[-1] = pcm[kOut] = 0x5a;
    ProcessCommand process{{Process, 5, 14, 0, context}, 0, 48000, kFirst, 480, static_cast<uint32_t>(input_bytes),
                           base, static_cast<uint32_t>(kOut), pcm};
    const auto process_and_check = [&] {
        check(enqueue(apu, &process.id, nullptr) == S_OK && dequeue(apu, &result) == S_OK && result.error == S_OK,
              "the process command decodes a packet");
        check(result.id.sequence == 14 && result.frames == kKept && result.output_bytes == kOut &&
                  result.input_bytes == static_cast<uint32_t>(input_bytes) && result.output == pcm && result.state == 3,
              "completion reports the actual PCM size after pre-skip and capacity limits");
        bool same = true;
        float peak = 0;
        for (unsigned channel = 0; channel < 2; ++channel) {
            for (unsigned i = 0; i < kKept; ++i) {
                float sample = 0;
                std::memcpy(&sample, pcm + (channel * kKept + i) * sizeof(float), sizeof(float));
                same &= sample == expected[2 * (kFirst + i) + channel];
                if (std::abs(sample) > peak) peak = std::abs(sample);
            }
        }
        check(same && peak > 0.1f && pcm[-1] == 0x5a && pcm[kOut] == 0x5a,
              "unaligned planar output matches the reference without touching adjacent bytes");
    };
    process_and_check();
    const Command reset{Reset, 5, 15, 0, context};
    check(enqueue(apu, &reset, nullptr) == S_OK && dequeue(apu, &result) == S_OK && result.error == S_OK,
          "a stream reset completes");
    process_and_check();
    process.output = base + kBytes - 1;
    check(enqueue(apu, &process.id, nullptr) == S_OK && dequeue(apu, &result) == S_OK &&
              result.error == E_INVALIDARG && result.output_bytes == 0 && base[kBytes - 1] == 1,
          "a buffer beyond shared memory fails without writing");
#endif

    const Command close{Deactivate, 5, 16, 0, context};
    check(enqueue(apu, &close, nullptr) == S_OK && dequeue(apu, &result) == S_OK && result.id.type == Deactivate &&
              result.error == S_OK, "deactivation completes");
    check(FAILED(dequeue(apu, &result)), "an empty queue reports no result");
    check(disconnect(apu) == S_OK, "disconnect releases the connection");

    // XDspConnectWithMaximumStreamLimit(buffer, u32, u32, 0x80, 1, handle*), success read as a return of 0.
    alignas(64) static uint8_t dsp_buffer[4096];
    void* dsp = nullptr;
    check(dsp_connect(dsp_buffer, 0, 0, 0x80, 1, &dsp) == 0 && dsp, "XDspConnectWithMaximumStreamLimit returns 0 and a handle");
    const uint8_t description[0x1c] = {};
    uint32_t* status = nullptr;
    void* stream = nullptr;
    check(dsp_activate(dsp, description, reinterpret_cast<void**>(&status), &stream) == 0, "XDspActivate returns 0");
    check(status && stream && static_cast<void*>(status) != stream, "XDspActivate writes both outputs");
    uint32_t id = 0;
    check(dsp_submit(stream, dsp_buffer, &id) == 0, "XDspSubmitCommand returns 0");
    // What the title's wait reads: no error at +0xc and the submitted id at +4.
    check(status && status[3] == 0 && status[1] == id, "the status block reports the submitted command as done");
    check(dsp_deactivate(dsp, 0, 0, 0) == 0, "XDspDeactivate returns 0");
    check(dsp_disconnect(dsp) == 0, "XDspDisconnect returns 0");

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
