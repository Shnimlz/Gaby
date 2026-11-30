#include "xbox_present.h"

#include "../src/vulkan_present.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

static std::mutex g_diag_rt_mu;
static std::vector<std::pair<std::uint64_t, ID3D12Resource*>> g_diag_4k_rts;
static std::atomic<bool> g_diag_video_uploaded{false};

extern "C" void gabriela_diag_note_video_upload() {
    g_diag_video_uploaded.store(true, std::memory_order_relaxed);
}

extern "C" void gabriela_diag_note_4k_rt(std::uint64_t id, void* res) {
    std::lock_guard lock(g_diag_rt_mu);
    for (const auto& kv : g_diag_4k_rts)
        if (kv.first == id) return;
    if (g_diag_4k_rts.size() < 16) g_diag_4k_rts.push_back({id, static_cast<ID3D12Resource*>(res)});
}

namespace rt::d3d12 {

namespace {

using gabriela::FramePacer;
namespace hr = gabriela::pacer_hr;

HRESULT from_pacer(std::int32_t value) { return HRESULT(value); }

// The fixed text of a log line is printed once per object.
void log_once(bool& done, const char* text) {
    if (done) return;
    done = true;
    std::fprintf(stderr, "[rt] present: %s\n", text);
}

}  // namespace

XboxPresentation::XboxPresentation(std::unique_ptr<WindowPresenter> presenter, gabriela::FrameClock* clock,
                                   std::shared_ptr<gabriela::FrameTokenSource> tokens)
    : presenter_(std::move(presenter)),
      own_clock_(clock ? nullptr : std::make_unique<gabriela::SteadyFrameClock>()),
      pacer_(clock ? *clock : *own_clock_, std::move(tokens)) {
    // A present waiting for a swapchain image gives up once SuspendX has been called.
    presenter_->set_abort([this] { return pacer_.suspended(); });
    // GABRIELA_SDR_EOTF=gamma22 (or 2.2, any case) decodes SDR with a pure power of 2.2 instead of piecewise sRGB; "srgb" or
    // unset keeps the default; anything else (also a value too long for the buffer, ERANGE) is logged once and ignored.
    char eotf[32] = {};
    std::size_t eotf_length = 0;
    const errno_t env = getenv_s(&eotf_length, eotf, "GABRIELA_SDR_EOTF");
    if (env == 0 && eotf_length > 1) {
        if (!_stricmp(eotf, "gamma22") || !_stricmp(eotf, "2.2")) sdr_eotf_ = gabriela::PresentPlanes::SdrEotf::gamma22;
        else if (_stricmp(eotf, "srgb") != 0)
            std::fprintf(stderr, "[rt] present: GABRIELA_SDR_EOTF=%s is not srgb, gamma22 or 2.2: piecewise sRGB used\n", eotf);
    } else if (env == ERANGE) {
        std::fprintf(stderr, "[rt] present: GABRIELA_SDR_EOTF is too long to be srgb, gamma22 or 2.2: piecewise sRGB used\n");
    }
    display_white_thread_ = std::thread([this] { display_white_worker(); });
}

XboxPresentation::~XboxPresentation() {
    {
        std::lock_guard lock(worker_mutex_);
        worker_stop_ = true;
    }
    worker_wake_.notify_all();
    display_white_thread_.join();
    presenter_->set_abort(nullptr);
}

// Windows' SDR white level costs a QueryDisplayConfig and two DisplayConfigGetDeviceInfo calls (measured in
// xbox_present_test, docs section 4.5): too much for the present path, which would hitch once a second and feed the pacer.
// So it is read here, about once a second while an HDR10 swapchain is in use, and PresentX reads the cached value.
void XboxPresentation::display_white_worker() {
    std::unique_lock lock(worker_mutex_);
    while (!worker_stop_) {
        if (white_wanted_.load()) {
            lock.unlock();
            const float nits = presenter_->display_sdr_white_nits();
            if (nits > 0.0f) display_white_ = nits;  // a failed query keeps the last good value
            lock.lock();
        }
        worker_wake_.wait_for(lock, std::chrono::seconds(1), [this] { return worker_stop_; });
    }
}

float XboxPresentation::effective_sdr_white_nits() {
    if (sdr_white_override_ > 0.0f) return sdr_white_override_;
    if (!presenter_->hdr_active()) return 203.0f;  // the Windows setting belongs to HDR mode
    if (!white_wanted_.exchange(true)) {  // first HDR10 present: have it read now
        std::lock_guard lock(worker_mutex_);
        worker_wake_.notify_all();
    }
    const float cached = display_white_;
    return cached > 0.0f ? cached : 203.0f;
}

HRESULT XboxPresentation::SetFrameIntervalX(IUnknown*, UINT interval_period_us, UINT latency, UINT flags) {
    return from_pacer(pacer_.set_frame_interval(interval_period_us, latency, flags));
}

HRESULT XboxPresentation::ScheduleFrameEventX(UINT event, UINT offset_us, UINT flags) {
    return from_pacer(pacer_.schedule_frame_event(event, offset_us, flags));
}

HRESULT XboxPresentation::WaitFrameEventX(UINT event, DWORD timeout_ms, UINT flags, std::uint64_t* token) {
    return from_pacer(pacer_.wait_frame_event(event, timeout_ms, flags, token));
}

HRESULT XboxPresentation::GetFrameStatisticsX(std::uint64_t token, UINT type_mask, UINT* count,
                                              gabriela::FrameStatistic* out) {
    return from_pacer(pacer_.get_frame_statistics(token, type_mask, count, out));
}

HRESULT XboxPresentation::PresentX(UINT plane_count, const XboxPresentPlaneParameters* planes,
                                   const XboxPresentParameters* params) {
    std::lock_guard serialise(present_mutex_);
    if (plane_count > 2 || (plane_count && !planes)) return E_INVALIDARG;
    if (pacer_.suspended()) return from_pacer(hr::invalid_state);
    // A zero, negative or NaN threshold never tears.
    const float threshold = params ? params->ImmediateThresholdPercent : 0.0f;
    const bool wants_tear = threshold > 0.0f;
    if (wants_tear && !presenter_->tear_supported())
        log_once(logged_threshold_,
                 "ImmediateThresholdPercent has no effect on this swapchain (tearing disabled by GABRIELA_PRESENT_NO_TEAR, "
                 "no VK_KHR/EXT_swapchain_maintenance1, or no IMMEDIATE/FIFO_RELAXED mode the surface can switch to): "
                 "a late frame waits for the next vblank");

    // Unpaced (no interval registered): do not hold the queue for vblanks.
    const UINT sync_interval = pacer_.registered() ? 1 : 0;

    if (plane_count == 0) {
        const HRESULT result = presenter_->present_blank(sync_interval);
        if (SUCCEEDED(result)) {
            pacer_.note_untokened_present();
            ++presents_;
        }
        return result;
    }

    // All planes carry the token of one frame.
    const std::uint64_t token = planes[0].Token;
    static const bool heap_validate_enabled = [] {
        const char* v = std::getenv("GABRIELA_HEAP_VALIDATE");
        return v && v[0] != '\0' && v[0] != '0';
    }();
    static bool heap_validate_failed = false;
    if (heap_validate_enabled && !heap_validate_failed && (presents_ % 10) == 0) {
        if (!::HeapValidate(::GetProcessHeap(), 0, nullptr)) {
            heap_validate_failed = true;
            std::fprintf(stderr, "[rt] diag: HeapValidate(GetProcessHeap) FAILED at PresentX #%llu\n",
                         static_cast<unsigned long long>(presents_ + 1));
            std::fflush(stderr);
        }
    }
    if (presents_ < 5 || (presents_ % 300) == 0) {
        ID3D12Resource* r0 = (planes[0].ResourceCount > 0 && planes[0].ppResources) ? planes[0].ppResources[0] : nullptr;
        D3D12_RESOURCE_DESC rd{};
        if (r0) rd = r0->GetDesc();
        std::fprintf(stderr, "[rt] diag: PresentX_in #%llu res=%p id=%llu (%llux%u fmt=%u) cs=%u planes=%d\n",
                     static_cast<unsigned long long>(presents_ + 1), static_cast<void*>(r0),
                     static_cast<unsigned long long>(r0 ? resource_id(r0) : 0),
                     static_cast<unsigned long long>(rd.Width), rd.Height, static_cast<unsigned>(rd.Format),
                     static_cast<unsigned>(planes[0].ColorSpace), int(plane_count));
    }
    for (UINT i = 0; i < plane_count; ++i) {
        const XboxPresentPlaneParameters& plane = planes[i];
        if (plane.Token != token || plane.ResourceCount == 0 || !plane.ppResources || !plane.ppResources[0])
            return E_INVALIDARG;
        // Both paths read ppResources[0] only: a plane with several resources would silently lose the others and could show
        // the wrong frame, so it is refused (before anything is presented) until it is modelled. What the console does
        // with ResourceCount above 1 (views? stereo?) is unmeasured.
        if (plane.ResourceCount != 1) {
            log_once(logged_resource_count_, "PresentX plane with ResourceCount other than 1: not implemented, refused");
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    // Only a token that was never handed out is refused. Null, stale and repeated tokens are presented anyway (what the
    // console does with them is unmeasured, and a title that does it must not freeze); each kind is logged once.
    FramePacer::TokenIssue issue{};
    if (const std::int32_t checked = pacer_.check_present_token(token, &issue); checked != hr::ok)
        return from_pacer(checked);
    switch (issue) {
    case FramePacer::TokenIssue::null_token:
        log_once(logged_null_token_, "PresentX with the null token: presented anyway (real behaviour unmeasured)");
        break;
    case FramePacer::TokenIssue::stale:
        log_once(logged_stale_token_, "PresentX with a token older than the last presented: presented anyway");
        break;
    case FramePacer::TokenIssue::repeated:
        log_once(logged_repeated_token_, "PresentX with the token of the last present again: presented anyway");
        break;
    case FramePacer::TokenIssue::none:
        break;
    }

    // What each plane asks for. Colour spaces other than HDR10 are composed as the SDR default (logged once).
    const auto is_hdr10 = [&](const XboxPresentPlaneParameters& p) {
        if (p.ColorSpace != xbox_color_space_g22_p709 && p.ColorSpace != xbox_color_space_g2084_p2020)
            log_once(logged_color_space_, "a present plane's DXGI colour space is neither G22/P709 nor G2084/P2020: composed as SDR G22/P709");
        return p.ColorSpace == xbox_color_space_g2084_p2020;
    };
    // The extra fields are unmeasured, so they are read defensively: a placement that is not a sane sub-rectangle of the output
    // (also NaN) counts as none, an unknown filter as the default, unknown flag bits are ignored, extended descriptors are
    // not read; each is logged once and the frame is shown anyway (a title must not freeze on a field we misread).
    const auto placement = [&](const XboxPresentPlaneParameters& p) -> const XboxViewRect* {
        const XboxViewRect* r = p.pDestPlacementBase;
        if (!r) return nullptr;
        if (!(r->left >= 0.0f && r->left < r->right && r->right <= 1.0f && r->top >= 0.0f && r->top < r->bottom &&
              r->bottom <= 1.0f)) {
            log_once(logged_extras_, "a present plane's pDestPlacementBase is not a sub-rectangle of 0..1: ignored (whole output)");
            return nullptr;
        }
        return (r->left == 0.0f && r->top == 0.0f && r->right == 1.0f && r->bottom == 1.0f) ? nullptr : r;
    };
    const auto filter_of = [&](const XboxPresentPlaneParameters& p) {
        if (p.ScaleFilter == xbox_scale_filter_point || p.ScaleFilter == xbox_scale_filter_linear) return p.ScaleFilter;
        if (p.ScaleFilter != xbox_scale_filter_default)
            log_once(logged_extras_, "a present plane's ScaleFilter is not a known value: default filter");
        return int(xbox_scale_filter_default);
    };
    for (UINT i = 0; i < plane_count; ++i)
        if (planes[i].ExtendedDescCount)
            log_once(logged_extras_, "a present plane has extended descriptors: ignored");
    const bool hdr0 = is_hdr10(planes[0]);
    // Plane 1 is composed over plane 0 only when flagged an overlay (hypothesis). Otherwise it is not shown, as before: in
    // the public HDR sample it is the GameDVR copy of the frame, and blending a plane we cannot tell apart from it risks
    // drawing the frame twice with an alpha that was never meant to be blended.
    const bool overlay = plane_count == 2 && (planes[1].Flags & xbox_plane_flag_overlay) != 0;
    if (plane_count == 2 && !overlay)
        log_once(logged_planes_, "PresentX with 2 planes and no overlay flag on plane 1: only plane 0 is shown (plane 1 is taken "
                                 "as the GameDVR copy of the frame)");
    const bool compose = hdr0 || placement(planes[0]) || filter_of(planes[0]) != xbox_scale_filter_default || overlay;

    static std::uint64_t dump_counter = 0;
    ++dump_counter;
    // GABRIELA_DUMP_FRAME=video samples after the first decoded plane reaches Vulkan.
    constexpr std::uint64_t dump_video = UINT64_MAX;
    static const std::uint64_t dump_frame = []() -> std::uint64_t {
        char buf[8] = {};
        size_t len = 0;
        if (getenv_s(&len, buf, "GABRIELA_DUMP_FRAME") != 0 || len <= 1 || buf[0] == '0') return 0;
        if (std::strcmp(buf, "video") == 0) return dump_video;
        if (buf[0] < '0' || buf[0] > '9') return 1;
        char* end = nullptr;
        const auto frame = std::strtoull(buf, &end, 10);
        return *end == '\0' && frame > 1 ? frame : 1;
    }();
    static std::uint64_t first_video_capture = 0;
    if (dump_frame == dump_video && !first_video_capture && g_diag_video_uploaded.load(std::memory_order_relaxed))
        first_video_capture = dump_counter + 4;
    const bool capture_frame = dump_frame == dump_video
        ? first_video_capture && (dump_counter == first_video_capture || dump_counter == first_video_capture + 60)
        : dump_frame > 1 ? dump_counter == dump_frame
                         : dump_frame == 1 && (dump_counter == 600 || dump_counter == 1000);
    if (capture_frame) {
        ID3D12Resource* src = planes[0].ppResources[0];
        const D3D12_RESOURCE_DESC d = src->GetDesc();
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width > 0 && d.Height > 0 &&
            (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
             d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) {
            const UINT w = static_cast<UINT>(d.Width), h = d.Height;
            std::vector<std::uint8_t> px(std::size_t(w) * h * 4, 0);
            const HRESULT rhr = src->ReadFromSubresource(px.data(), w * 4, w * h * 4, 0, nullptr);
            std::uint64_t nonzero = 0, sum_r = 0, sum_g = 0, sum_b = 0;
            std::uint8_t max_r = 0, max_g = 0, max_b = 0;
            for (std::size_t i = 0; i < px.size(); i += 4) {
                if (px[i] || px[i + 1] || px[i + 2]) ++nonzero;
                sum_r += px[i]; sum_g += px[i + 1]; sum_b += px[i + 2];
                if (px[i] > max_r) max_r = px[i];
                if (px[i + 1] > max_g) max_g = px[i + 1];
                if (px[i + 2] > max_b) max_b = px[i + 2];
            }
            std::fprintf(stderr,
                         "[rt] diag: FRAME_DUMP #%llu hr=0x%08lx %ux%u fmt=%d nonzero=%llu/%llu max=(%u,%u,%u) avg=(%llu,%llu,%llu)\n",
                         static_cast<unsigned long long>(dump_counter), static_cast<unsigned long>(rhr), w, h,
                         int(d.Format), static_cast<unsigned long long>(nonzero),
                         static_cast<unsigned long long>(std::uint64_t(w) * h), unsigned(max_r), unsigned(max_g),
                         unsigned(max_b), static_cast<unsigned long long>(sum_r / (std::uint64_t(w) * h)),
                         static_cast<unsigned long long>(sum_g / (std::uint64_t(w) * h)),
                         static_cast<unsigned long long>(sum_b / (std::uint64_t(w) * h)));
            if (SUCCEEDED(rhr)) {
                char path[128];
                std::snprintf(path, sizeof(path), "Z:\\tmp\\gabriela_frame_%llu.ppm",
                              static_cast<unsigned long long>(dump_counter));
                if (FILE* f = std::fopen(path, "wb")) {
                    const UINT dw = w / 4, dh = h / 4;
                    std::fprintf(f, "P6\n%u %u\n255\n", dw, dh);
                    const bool bgr = (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
                    for (UINT y = 0; y < dh; ++y) {
                        for (UINT x = 0; x < dw; ++x) {
                            const std::size_t off = (std::size_t(y * 4) * w + (x * 4)) * 4;
                            const std::uint8_t rgb[3] = {bgr ? px[off + 2] : px[off], px[off + 1],
                                                         bgr ? px[off] : px[off + 2]};
                            std::fwrite(rgb, 1, 3, f);
                        }
                    }
                    std::fclose(f);
                }
            }
        }
        // Also dump any other 4K render targets (e.g. offscreen Scaleform UI RT) at frame 600!
        if (dump_counter == 600) {
            std::vector<std::pair<std::uint64_t, ID3D12Resource*>> rts;
            {
                std::lock_guard lock(g_diag_rt_mu);
                rts = g_diag_4k_rts;
            }
            int idx = 0;
            for (const auto& [rt_id, rt_res] : rts) {
                if (!rt_res || rt_res == planes[0].ppResources[0]) continue;
                const D3D12_RESOURCE_DESC rd = rt_res->GetDesc();
                if (rd.Format != DXGI_FORMAT_R8G8B8A8_UNORM && rd.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
                    rd.Format != DXGI_FORMAT_B8G8R8A8_UNORM && rd.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) continue;
                const UINT rw = static_cast<UINT>(rd.Width), rh = rd.Height;
                std::vector<std::uint8_t> rpx(std::size_t(rw) * rh * 4, 0);
                const HRESULT rhr2 = rt_res->ReadFromSubresource(rpx.data(), rw * 4, rw * rh * 4, 0, nullptr);
                std::uint64_t nz = 0, sr = 0, sg = 0, sb = 0;
                std::uint8_t mr = 0, mg = 0, mb = 0;
                for (std::size_t i = 0; i < rpx.size(); i += 4) {
                    if (rpx[i] || rpx[i + 1] || rpx[i + 2]) ++nz;
                    sr += rpx[i]; sg += rpx[i + 1]; sb += rpx[i + 2];
                    if (rpx[i] > mr) mr = rpx[i];
                    if (rpx[i + 1] > mg) mg = rpx[i + 1];
                    if (rpx[i + 2] > mb) mb = rpx[i + 2];
                }
                std::fprintf(stderr,
                             "[rt] diag: RT_DUMP #%d id=%llu hr=0x%08lx %ux%u fmt=%d nonzero=%llu/%llu max=(%u,%u,%u) avg=(%llu,%llu,%llu)\n",
                             idx, static_cast<unsigned long long>(rt_id), static_cast<unsigned long>(rhr2), rw, rh,
                             int(rd.Format), static_cast<unsigned long long>(nz),
                             static_cast<unsigned long long>(std::uint64_t(rw) * rh), unsigned(mr), unsigned(mg),
                             unsigned(mb), static_cast<unsigned long long>(sr / (std::uint64_t(rw) * rh)),
                             static_cast<unsigned long long>(sg / (std::uint64_t(rw) * rh)),
                             static_cast<unsigned long long>(sb / (std::uint64_t(rw) * rh)));
                if (SUCCEEDED(rhr2) && nz > 0) {
                    char rpath[128];
                    std::snprintf(rpath, sizeof(rpath), "Z:\\tmp\\gabriela_rt_%d.ppm", idx);
                    if (FILE* rf = std::fopen(rpath, "wb")) {
                        const UINT dw = rw / 4, dh = rh / 4;
                        std::fprintf(rf, "P6\n%u %u\n255\n", dw, dh);
                        for (UINT y = 0; y < dh; ++y)
                            for (UINT x = 0; x < dw; ++x) {
                                const std::size_t off = (std::size_t(y * 4) * rw + (x * 4)) * 4;
                                const std::uint8_t rgb[3] = {rpx[off], rpx[off + 1], rpx[off + 2]};
                                std::fwrite(rgb, 1, 3, rf);
                            }
                        std::fclose(rf);
                    }
                }
                ++idx;
            }
        }
    }

    if (compose) {
        // Every shown plane: a 2D texture, a source rectangle inside it, a placement inside the output.
        gabriela::PresentPlanes composed;
        composed.count = overlay ? 2 : 1;
        composed.sdr_white_nits = effective_sdr_white_nits();
        composed.sdr_eotf = sdr_eotf_;
        composed.hdr_peak_nits = hdr_peak_nits_;
        for (UINT i = 0; i < composed.count; ++i) {
            const XboxPresentPlaneParameters& p = planes[i];
            ID3D12Resource* source = p.ppResources[0];
            const D3D12_RESOURCE_DESC source_desc = source->GetDesc();
            if (source_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return E_INVALIDARG;
            const D3D12_RECT* source_rect = p.pSrcViewRects;
            if (source_rect && (source_rect->left < 0 || source_rect->top < 0 || source_rect->left >= source_rect->right ||
                                source_rect->top >= source_rect->bottom || UINT64(source_rect->right) > source_desc.Width ||
                                UINT(source_rect->bottom) > source_desc.Height))
                return E_INVALIDARG;
            const XboxViewRect* place = placement(p);
            gabriela::PresentPlane& out = composed.plane[i];
            out.source = resource_id(source);
            if (source_rect) {
                out.source_rect = {source_rect->left, source_rect->top, source_rect->right, source_rect->bottom};
                out.has_source_rect = true;
            }
            if (place) {
                out.dest[0] = place->left;
                out.dest[1] = place->top;
                out.dest[2] = place->right;
                out.dest[3] = place->bottom;
            }
            out.point_filter = filter_of(p) == xbox_scale_filter_point;
            out.hdr10 = is_hdr10(p);
            out.straight_alpha = (p.Flags & xbox_plane_flag_straight_alpha) != 0;
        }
        bool tear = false;
        if (wants_tear && sync_interval > 0 && presenter_->tear_supported()) {
            const FramePacer::PresentTiming timing = pacer_.present_timing(token);
            tear = gabriela::decide_present_sync(timing.late_us, timing.period_us, threshold) == gabriela::PresentSync::immediate;
        }
        const HRESULT result = presenter_->present_planes(composed, sync_interval, tear);
        static std::uint64_t dump_counter = 0;
        ++dump_counter;
        if (dump_frame == 1 && (dump_counter == 2500 || dump_counter == 4000)) {
            ID3D12Resource* src = planes[0].ppResources[0];
            const D3D12_RESOURCE_DESC d = src->GetDesc();
            if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width > 0 && d.Height > 0 &&
                (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                 d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) {
                const UINT w = static_cast<UINT>(d.Width), h = d.Height;
                std::vector<std::uint8_t> px(std::size_t(w) * h * 4, 0);
                const HRESULT rhr = src->ReadFromSubresource(px.data(), w * 4, w * h * 4, 0, nullptr);
                std::uint64_t nonzero = 0, sum_r = 0, sum_g = 0, sum_b = 0;
                std::uint8_t max_r = 0, max_g = 0, max_b = 0;
                for (std::size_t i = 0; i < px.size(); i += 4) {
                    if (px[i] || px[i + 1] || px[i + 2]) ++nonzero;
                    sum_r += px[i]; sum_g += px[i + 1]; sum_b += px[i + 2];
                    if (px[i] > max_r) max_r = px[i];
                    if (px[i + 1] > max_g) max_g = px[i + 1];
                    if (px[i + 2] > max_b) max_b = px[i + 2];
                }
                std::fprintf(stderr,
                             "[rt] diag: FRAME_DUMP #%llu hr=0x%08lx %ux%u fmt=%d nonzero=%llu/%llu max=(%u,%u,%u) avg=(%llu,%llu,%llu)\n",
                             static_cast<unsigned long long>(dump_counter), static_cast<unsigned long>(rhr), w, h,
                             int(d.Format), static_cast<unsigned long long>(nonzero),
                             static_cast<unsigned long long>(std::uint64_t(w) * h), unsigned(max_r), unsigned(max_g),
                             unsigned(max_b), static_cast<unsigned long long>(sum_r / (std::uint64_t(w) * h)),
                             static_cast<unsigned long long>(sum_g / (std::uint64_t(w) * h)),
                             static_cast<unsigned long long>(sum_b / (std::uint64_t(w) * h)));
                if (SUCCEEDED(rhr)) {
                    char path[128];
                    std::snprintf(path, sizeof(path), "Z:\\tmp\\gabriela_frame_%llu.ppm",
                                  static_cast<unsigned long long>(dump_counter));
                    if (FILE* f = std::fopen(path, "wb")) {
                        const UINT dw = w / 4, dh = h / 4;
                        std::fprintf(f, "P6\n%u %u\n255\n", dw, dh);
                        const bool bgr = (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
                        for (UINT y = 0; y < dh; ++y) {
                            for (UINT x = 0; x < dw; ++x) {
                                const std::size_t off = (std::size_t(y * 4) * w + (x * 4)) * 4;
                                const std::uint8_t rgb[3] = {bgr ? px[off + 2] : px[off], px[off + 1],
                                                             bgr ? px[off] : px[off + 2]};
                                std::fwrite(rgb, 1, 3, f);
                            }
                        }
                        std::fclose(f);
                    }
                }
            }
        }
        if (FAILED(result)) return pacer_.suspended() ? from_pacer(hr::invalid_state) : result;
        pacer_.commit_present_token(token, plane_count,
                                    tear && presenter_->last_present_tore() ? gabriela::PresentSync::immediate
                                                                            : gabriela::PresentSync::vblank);
        ++presents_;
        return S_OK;
    }

    const XboxPresentPlaneParameters& plane = planes[0];
    ID3D12Resource* resource = plane.ppResources[0];
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return E_INVALIDARG;
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_HEAP_FLAGS heap_flags = D3D12_HEAP_FLAG_NONE;
    if (SUCCEEDED(resource->GetHeapProperties(&heap, &heap_flags)) && !(heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY))
        log_once(logged_display_, "a present plane's resource was created without D3D12_HEAP_FLAG_ALLOW_DISPLAY; presenting it anyway");

    const D3D12_RECT* rect = plane.pSrcViewRects;
    if (rect && (rect->left < 0 || rect->top < 0 || rect->left >= rect->right || rect->top >= rect->bottom ||
                 UINT64(rect->right) > desc.Width || UINT(rect->bottom) > desc.Height))
        return E_INVALIDARG;

    // How late the frame is, now that everything that can refuse it has: past the vblank it was due at, by what part of
    // the interval the scan has moved on. The presenter says whether it really queued it as a tear.
    FramePacer::PresentTiming timing;
    bool tear = false;
    if (wants_tear && sync_interval > 0 && presenter_->tear_supported()) {
        timing = pacer_.present_timing(token);
        tear = gabriela::decide_present_sync(timing.late_us, timing.period_us, threshold) == gabriela::PresentSync::immediate;
    }
    const HRESULT result = presenter_->present(resource, sync_interval, rect, tear);
    if (FAILED(result)) return pacer_.suspended() ? from_pacer(hr::invalid_state) : result;
    pacer_.commit_present_token(token, plane_count,
                                tear && presenter_->last_present_tore() ? gabriela::PresentSync::immediate
                                                                        : gabriela::PresentSync::vblank);
    ++presents_;
    return S_OK;
}

// SuspendX and ResumeX do not take present_mutex_: a PresentX stuck waiting for a swapchain image must not hold them
// (it polls the suspended state and gives up). A present that was already past that point finishes normally.
HRESULT XboxPresentation::SuspendX(UINT) {
    pacer_.suspend();
    return S_OK;
}

HRESULT XboxPresentation::ResumeX() {
    pacer_.resume();
    return S_OK;
}

}  // namespace rt::d3d12
