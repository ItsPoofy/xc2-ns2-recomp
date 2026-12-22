// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "display/xc2_native_res.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/render_quality.h"

namespace xc2::display {

static int32_t g_boot_win_w = 0;
static int32_t g_boot_win_h = 0;

void set_boot_window_size(int32_t w, int32_t h) {
    g_boot_win_w = w;
    g_boot_win_h = h;
}

static bool operation_mode_is_handheld() {
    std::string mode = nxrt::config_get_str("am", "operation_mode", "docked");
    for (char& ch : mode) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return mode == "handheld";
}

// Resolve effective XC2 render mode & target dimensions:
// 1. In handheld mode, XC2 ignores the docked mode table (0x8d9ce0 / docked mode 5 at main+0xc346cc),
//    always rebuilds at 1280x720, upscales 720p->1080p, and sets a 1920x1080 window crop (#250).
//    Docked ultrawide / native_res / res_class overrides must stay off so dlss_rt output stays 1080p
//    (matching the 1920x1080 crop) and ScnObjCam aspect is not distorted.
// 2. Explicit [xc2] native_res > 0 takes precedence with [xc2] native_w/native_h / [xc2] res_class.
// 3. When [xc2] native_res == 0 (the default), [upscale] render_quality uses the NVN attachment scaling path in
//    nvn_gpu_texture.cpp (quality_scales) together with lock_render_size() (#47).
RenderIntent resolve_render_intent() {
    static const RenderIntent resolved = [] {
        RenderIntent r;
        int32_t am_w = 1920, am_h = 1080;
        const bool have_am_res = [&] {
            const std::string am_res = nxrt::config_get_str("am", "resolution", "");
            const size_t xpos = am_res.find_first_of("xX");
            if (xpos == std::string::npos) return false;
            const int32_t pw = std::atoi(am_res.c_str());
            const int32_t ph = std::atoi(am_res.c_str() + xpos + 1);
            if (pw >= 1280 && ph >= 720 && pw <= 7680 && ph <= 4320) {
                am_w = pw;
                am_h = ph;
                return true;
            }
            return false;
        }();
        const bool handheld = operation_mode_is_handheld();
        int64_t explicit_mode = nxrt::config_get_int("xc2", "native_res", 0);
        int64_t explicit_rcls = nxrt::config_get_int("xc2", "res_class", 0);
        const std::string uw_cfg = nxrt::config_get_str("xc2", "ultrawide", "auto");
        const bool uw_off = (uw_cfg == "off" || uw_cfg == "0" || uw_cfg == "false" || uw_cfg == "OFF" || uw_cfg == "FALSE");
        const bool non_16_9_boot = (!uw_off && g_boot_win_w >= 1280 && g_boot_win_h >= 720 && [&] {
            const double asp = static_cast<double>(g_boot_win_w) / static_cast<double>(g_boot_win_h);
            return asp > 1.85 || asp < 1.72;
        }());
        if (handheld) {
            if (non_16_9_boot || explicit_mode > 0 || explicit_rcls > 0) {
                NXLOG_I("xc2", "native_res: handheld mode active; skipping docked ultrawide/native_res overrides (win=%dx%d, native_res=%lld, res_class=%lld)",
                        g_boot_win_w, g_boot_win_h, static_cast<long long>(explicit_mode), static_cast<long long>(explicit_rcls));
            }
            r.w = am_w;
            r.h = am_h;
            return r;
        }
        if (non_16_9_boot) {
            double tw = static_cast<double>(g_boot_win_w);
            double th = static_cast<double>(g_boot_win_h);
            if (tw > 3840.0) { th *= 3840.0 / tw; tw = 3840.0; }
            if (th > 2160.0) { tw *= 2160.0 / th; th = 2160.0; }
            int32_t uw_w = std::clamp<int32_t>((static_cast<int32_t>(std::llround(tw)) + 8) & ~15, 640, 3840);
            int32_t uw_h = std::clamp<int32_t>((static_cast<int32_t>(std::llround(th)) + 4) & ~7, 360, 2160);
            r.ultrawide = true;
            r.uw_base_w = uw_w;
            r.uw_base_h = uw_h;
            if (explicit_mode <= 0) explicit_mode = 2;
            explicit_rcls = 4;
        }
        if (explicit_mode > 0) {
            r.mode = explicit_mode;
            r.rcls = explicit_rcls;
            const int32_t def_w = r.ultrawide ? r.uw_base_w : (have_am_res ? am_w : 2560);
            const int32_t def_h = r.ultrawide ? r.uw_base_h : (have_am_res ? am_h : 1440);
            const int64_t cw = nxrt::config_get_int("xc2", "native_w", 0);
            const int64_t ch = nxrt::config_get_int("xc2", "native_h", 0);
            const std::string q_key = nxrt::config_get_str("upscale", "render_quality", "");
            const nxrt::RenderQualityMode* rq = nxrt::render_quality_mode(q_key.c_str());
            if (cw <= 0 && ch <= 0 && explicit_mode == 2 && rq && rq->share > 0.0) {
                // Honor [upscale] render_quality % when native_res=2 has no explicit native_w/native_h override (issue #94).
                // Align to 4 pixels to match XC2's f_710085f090 internal 4-pixel rounding.
                r.w = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(def_w) * rq->share * 0.25) * 4), 640, def_w);
                r.h = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(def_h) * rq->share * 0.25) * 4), 360, def_h);
                r.from_quality = true;
                r.quality_key = rq->key;
            } else {
                r.w = cw > 0 ? static_cast<int32_t>(cw) : def_w;
                r.h = ch > 0 ? static_cast<int32_t>(ch) : def_h;
            }
        } else {
            r.rcls = explicit_rcls;
            r.w = am_w;
            r.h = am_h;
        }
        return r;
    }();
    return resolved;
}

// The dynamic-resolution lock: when native_res is off, any render quality but the console's implies it; otherwise [upscale] lock_render_size decides.
bool lock_render_size() {
    static const bool on = [] {
        if (resolve_render_intent().mode > 0) return false;
        const nxrt::RenderQualityMode* m = nxrt::render_quality_mode(nxrt::config_get_str("upscale", "render_quality", "").c_str());
        if (m && m->share > 0.0) return true;
        return nxrt::config_get_bool("upscale", "lock_render_size", false);
    }();
    return on;
}

// True when the upscaler the runtime is actually running keeps no temporal history. Only a spatial upscaler
// needs the game's Halton(2,3) sub-pixel jitter removed: with no accumulation every frame is a resample at a
// different sub-pixel offset, which is the wobbling moire in #94. TAAU / FSR / DLSS consume the jitter and must
// keep it. The answer comes from the runtime's live setting (F1 hot-switches it mid-session), not from the raw
// ini string, so the three mismatches reported in #94 - "spatial" not recognised, a case-sensitive compare, and
// a default that disagreed with the runtime's - cannot come back.
static bool upscaler_is_spatial() {
    std::string up = nxrt::nvn::dlss_live_info().upscaler;
    for (char& ch : up) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return up == "bilinear" || up == "spatial" || up == "nearest" || up == "none";
}

// Render context singleton (returned by main+0x7ccc20 / 0x7ccc30: *(uint64_t*)(main_base + 0x11c4090)).
static uint64_t xc2_render_ctx(uint64_t main_base) {
    const uint64_t slot = main_base + 0x11c4090ULL;
    if (!main_base || !nxrt::mem::is_mapped(slot, 8)) return 0;
    uint64_t ctx = 0;
    std::memcpy(&ctx, reinterpret_cast<const void*>(slot), 8);
    return ctx;
}

// Reads the active view slot index at ctx+0x1d54 (7508). Slot 0 is the main display view (0x71007cf984);
// non-zero slots are secondary offscreen 3D views (0x71007cf9d4, e.g. Poppi's Chapter 2 intro / Blade
// preview RTs whose dimensions scale relative to 1280x720).
static bool ctx_view_index(uint64_t ctx, uint32_t* out_idx) {
    if (!ctx || !nxrt::mem::is_mapped(ctx + 0x1d54ULL, 4)) return false;
    uint32_t idx = 0;
    std::memcpy(&idx, reinterpret_cast<const void*>(ctx + 0x1d54ULL), 4);
    if (out_idx) *out_idx = idx;
    return true;
}

static bool ctx_is_main_view(uint64_t ctx) {
    uint32_t idx = 0;
    if (!ctx_view_index(ctx, &idx)) return true;
    return idx == 0;
}

static bool rtmgr_is_main_view(uint64_t rtmgr) {
    if (!rtmgr || !nxrt::mem::is_mapped(rtmgr + 8, 8)) return true;
    uint64_t ctx = 0;
    std::memcpy(&ctx, reinterpret_cast<const void*>(rtmgr + 8), 8);
    return ctx_is_main_view(ctx);
}

// Checks that the active view slot is 0 and, when available, that obj matches slot 0's per-view object
// at *(ctx + 0x120) (ctx + 288, indexed by view_idx in main+0x7cfc5c / 0x7cfd60).
static bool obj_is_main_view(uint64_t main_base, uint64_t obj) {
    const uint64_t ctx = xc2_render_ctx(main_base);
    if (!ctx_is_main_view(ctx)) return false;
    if (obj && ctx && nxrt::mem::is_mapped(ctx + 0x120ULL, 8)) {
        uint64_t slot0 = 0;
        std::memcpy(&slot0, reinterpret_cast<const void*>(ctx + 0x120ULL), 8);
        if (slot0 && obj != slot0) return false;
    }
    return true;
}

// ---- native resolution & live aspect-ratio switching (3.0.1) ----------------------------------------------------------------
// [xc2] native_res = 0 (off) | 1 (native 100%, DLSS off) | 2 (DLSS/FSR at [xc2] native_w x native_h, used for ultrawide/non-16:9)
// [xc2] native_w / native_h: target 3D render size for native_res=2 (defaults to [am] resolution, fallback 2560x1440)
// [xc2] res_class  = 0 (auto) | 2 (force mode 5: 2560x1440) | 1 (force mode 1: 3840x2160)
// Supports live switching across 16:9 (Path A: NVN attachment scaling) and non-16:9 (Path B: 16:10/21:9/24:10/32:9 via
// engine docked mode 5 rodata patch + ScnObjCam aspect + 1-frame handshake with the NVN render thread to prevent double-scaling).
struct Xc2LiveResState {
    uint64_t main_base = 0;
    bool armed = false;
    bool explicit_native_res_at_boot = false;
    bool explicit_scale_at_boot = false;
    bool mode5_dim_writable = false;

    std::atomic<int64_t> nat_mode{0};
    std::atomic<int64_t> rcls{0};
    std::atomic<int64_t> effective_rcls{0};
    std::atomic<int32_t> nat_w{2560};
    std::atomic<int32_t> nat_h{1440};
    std::atomic<bool> lock_720{false};
    std::atomic<bool> uw_active{false};
    std::atomic<bool> uw_ever_active{false};
    std::atomic<float> uw_aspect{16.0f / 9.0f};
    std::atomic<uint32_t> nat_scale_gen{0};

    std::mutex cam_mu;
    float cam_known_aspects[16] = {};
    int cam_known_count = 0;

    enum class Phase { Idle, WaitNvnBypassForPathB, ApplyPathB, ApplyPathA, WaitGuestRebuildForPathA, WaitSettleForPathA };
    std::mutex req_mu;
    std::atomic<bool> has_pending{false};
    Phase phase = Phase::Idle;
    std::chrono::steady_clock::time_point patha_started{};   // when Path B -> Path A rt_rebuild was observed (settle timer)
    int patha_settle_frames = 0;
    uint64_t wait_nvn_epoch = 0;
    int32_t req_uw_w = 0, req_uw_h = 0;
    int32_t req_nat_w = 0, req_nat_h = 0;
    int req_pathA_h = 1080;
    std::string req_quality_key;
};
static Xc2LiveResState g_xc2_live_res;

static void xc2_note_cam_aspect(float asp) {
    std::lock_guard<std::mutex> lk(g_xc2_live_res.cam_mu);
    for (int i = 0; i < g_xc2_live_res.cam_known_count; ++i) {
        if (std::fabs(g_xc2_live_res.cam_known_aspects[i] - asp) < 0.01f) return;
    }
    if (g_xc2_live_res.cam_known_count < 16) {
        g_xc2_live_res.cam_known_aspects[g_xc2_live_res.cam_known_count++] = asp;
    }
}

static bool xc2_is_known_cam_aspect(float asp) {
    if (asp >= 1.70f && asp <= 1.85f) return true;
    std::lock_guard<std::mutex> lk(g_xc2_live_res.cam_mu);
    for (int i = 0; i < g_xc2_live_res.cam_known_count; ++i) {
        if (std::fabs(g_xc2_live_res.cam_known_aspects[i] - asp) < 0.02f) return true;
    }
    return false;
}

static void xc2_compute_uw_base(int out_w, int out_h, int32_t* uw_w, int32_t* uw_h) {
    double tw = static_cast<double>(out_w);
    double th = static_cast<double>(out_h);
    if (tw > 3840.0) { th *= 3840.0 / tw; tw = 3840.0; }
    if (th > 2160.0) { tw *= 2160.0 / th; th = 2160.0; }
    *uw_w = std::clamp<int32_t>((static_cast<int32_t>(std::llround(tw)) + 8) & ~15, 640, 3840);
    *uw_h = std::clamp<int32_t>((static_cast<int32_t>(std::llround(th)) + 4) & ~7, 360, 2160);
}

bool live_res_query(int out_w, int out_h, const char* quality_key, bool /*ultrawide_auto*/) {
    if (!g_xc2_live_res.armed || g_xc2_live_res.explicit_native_res_at_boot || g_xc2_live_res.explicit_scale_at_boot ||
        !g_xc2_live_res.mode5_dim_writable)
        return false;
    if (!nxrt::nvn::render_quality_live_supported()) return false;
    const nxrt::RenderQualityMode* rq = nxrt::render_quality_mode(quality_key);
    if (!rq || rq->share <= 0.0) return false;
    if (out_w < 1280 || out_h < 720 || out_w > 7680 || out_h > 4320) return false;
    return true;
}

bool live_res_apply(int out_w, int out_h, const char* quality_key, bool ultrawide_auto) {
    if (!live_res_query(out_w, out_h, quality_key, ultrawide_auto)) return false;
    const nxrt::RenderQualityMode* rq = nxrt::render_quality_mode(quality_key);
    const double asp = static_cast<double>(out_w) / static_cast<double>(out_h);
    const bool want_uw = !operation_mode_is_handheld() && ultrawide_auto && (asp > 1.85 || asp < 1.72);
    if (want_uw) {
        int32_t uw_w = 0, uw_h = 0;
        xc2_compute_uw_base(out_w, out_h, &uw_w, &uw_h);
        // Align to 4 pixels to match XC2's f_710085f090 internal 4-pixel rounding.
        const int32_t tw = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(uw_w) * rq->share * 0.25) * 4), 640, uw_w);
        const int32_t th = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(uw_h) * rq->share * 0.25) * 4), 360, uw_h);
        std::lock_guard<std::mutex> lk(g_xc2_live_res.req_mu);
        g_xc2_live_res.req_uw_w = uw_w;
        g_xc2_live_res.req_uw_h = uw_h;
        g_xc2_live_res.req_nat_w = tw;
        g_xc2_live_res.req_nat_h = th;
        g_xc2_live_res.req_quality_key = rq->key;
        const bool currently_path_b = (g_xc2_live_res.nat_mode.load(std::memory_order_acquire) == 2 &&
                                       g_xc2_live_res.phase != Xc2LiveResState::Phase::ApplyPathA &&
                                       g_xc2_live_res.phase != Xc2LiveResState::Phase::WaitGuestRebuildForPathA &&
                                       g_xc2_live_res.phase != Xc2LiveResState::Phase::WaitSettleForPathA);
        if (currently_path_b) {
            g_xc2_live_res.phase = Xc2LiveResState::Phase::ApplyPathB;
        } else {
            g_xc2_live_res.wait_nvn_epoch = nxrt::nvn::render_quality_applied_epoch() + 1;
            if (!nxrt::nvn::set_render_quality_bypass_live()) return false;
            g_xc2_live_res.phase = Xc2LiveResState::Phase::WaitNvnBypassForPathB;
        }
        g_xc2_live_res.has_pending.store(true, std::memory_order_release);
        return true;
    }

    // 16:9 Path A (NVN attachment scaling): when ultrawide is turned off on a taller display (e.g. 2560x1600),
    // fit 16:9 height to width (2560 -> 1440p, 1920 -> 1080p); on wider displays (e.g. 3440x1440), keep height.
    int target_h = out_h;
    if (asp < 1.72) target_h = static_cast<int>(std::llround(static_cast<double>(out_w) * 9.0 / 16.0));
    target_h = std::clamp(target_h, 720, 2160);
    std::lock_guard<std::mutex> lk(g_xc2_live_res.req_mu);
    const bool waiting_path_a = (g_xc2_live_res.phase == Xc2LiveResState::Phase::WaitGuestRebuildForPathA ||
                                 g_xc2_live_res.phase == Xc2LiveResState::Phase::WaitSettleForPathA);
    const bool guest_on_path_a = (g_xc2_live_res.nat_mode.load(std::memory_order_acquire) == 0);
    if (guest_on_path_a && !waiting_path_a) {
        g_xc2_live_res.phase = Xc2LiveResState::Phase::Idle;
        g_xc2_live_res.has_pending.store(false, std::memory_order_release);
        g_xc2_live_res.lock_720.store(true, std::memory_order_release);
        return nxrt::nvn::set_render_quality_live(target_h, rq->key);
    }
    g_xc2_live_res.req_pathA_h = target_h;
    g_xc2_live_res.req_quality_key = rq->key;
    if (!waiting_path_a) {
        g_xc2_live_res.phase = Xc2LiveResState::Phase::ApplyPathA;
    }
    g_xc2_live_res.has_pending.store(true, std::memory_order_release);
    return true;
}

static void xc2_tick_live_res_on_guest() {
    if (!g_xc2_live_res.has_pending.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_xc2_live_res.req_mu);
    if (g_xc2_live_res.phase == Xc2LiveResState::Phase::WaitNvnBypassForPathB) {
        if (nxrt::nvn::render_quality_applied_epoch() < g_xc2_live_res.wait_nvn_epoch) return;
        g_xc2_live_res.phase = Xc2LiveResState::Phase::ApplyPathB;
    }
    if (g_xc2_live_res.phase == Xc2LiveResState::Phase::ApplyPathB) {
        const uint64_t dim_addr = g_xc2_live_res.main_base + 0xc346ccULL;
        bool wrote_dims = false;
        if (nxrt::mem::is_mapped(dim_addr, 8)) {
            MEMORY_BASIC_INFORMATION mbi{};
            bool writable = false;
            if (VirtualQuery(reinterpret_cast<const void*>(dim_addr), &mbi, sizeof mbi) == sizeof mbi &&
                mbi.State == MEM_COMMIT) {
                const DWORD prot = mbi.Protect & 0xFF;
                writable = (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE) ||
                           nxrt::mem::protect(dim_addr, 8, nxrt::mem::Prot::RW);
            }
            if (writable) {
                const uint32_t target_dims[2] = {
                    static_cast<uint32_t>(g_xc2_live_res.req_uw_w),
                    static_cast<uint32_t>(g_xc2_live_res.req_uw_h),
                };
                std::memcpy(reinterpret_cast<void*>(dim_addr), target_dims, 8);
                wrote_dims = true;
            }
        }
        if (!wrote_dims) {
            NXLOG_W("xc2", "live_res: cannot make docked mode 5 rodata writable at 0x%llx; aborting Path B switch",
                    static_cast<unsigned long long>(dim_addr));
            g_xc2_live_res.phase = Xc2LiveResState::Phase::Idle;
            g_xc2_live_res.has_pending.store(false, std::memory_order_release);
            return;
        }
        const float new_asp = static_cast<float>(g_xc2_live_res.req_uw_w) / static_cast<float>(g_xc2_live_res.req_uw_h);
        xc2_note_cam_aspect(new_asp);
        g_xc2_live_res.uw_aspect.store(new_asp, std::memory_order_relaxed);
        g_xc2_live_res.uw_active.store(true, std::memory_order_relaxed);
        g_xc2_live_res.uw_ever_active.store(true, std::memory_order_relaxed);
        g_xc2_live_res.nat_w.store(g_xc2_live_res.req_nat_w, std::memory_order_relaxed);
        g_xc2_live_res.nat_h.store(g_xc2_live_res.req_nat_h, std::memory_order_relaxed);
        g_xc2_live_res.rcls.store(4, std::memory_order_relaxed);
        g_xc2_live_res.effective_rcls.store(2, std::memory_order_relaxed);
        g_xc2_live_res.nat_mode.store(2, std::memory_order_release);
        g_xc2_live_res.nat_scale_gen.fetch_add(1, std::memory_order_release);
        g_xc2_live_res.phase = Xc2LiveResState::Phase::Idle;
        g_xc2_live_res.has_pending.store(false, std::memory_order_release);
        NXLOG_I("xc2", "live_res: switched to engine non-16:9 %dx%d (render %dx%d, aspect %.4f, quality=%s)",
                g_xc2_live_res.req_uw_w, g_xc2_live_res.req_uw_h,
                g_xc2_live_res.req_nat_w, g_xc2_live_res.req_nat_h,
                static_cast<double>(new_asp), g_xc2_live_res.req_quality_key.c_str());
    } else if (g_xc2_live_res.phase == Xc2LiveResState::Phase::ApplyPathA) {
        g_xc2_live_res.uw_aspect.store(16.0f / 9.0f, std::memory_order_relaxed);
        g_xc2_live_res.uw_active.store(false, std::memory_order_relaxed);
        g_xc2_live_res.lock_720.store(true, std::memory_order_relaxed);
        // Explicitly force docked mode 1 (3840x2160 base, 1920x1080 DLSS output, 1280x720 render) via
        // rcls = 1 / effective_rcls = 0 so returning to 16:9 works even when the game booted at 1440p/ultrawide.
        g_xc2_live_res.rcls.store(1, std::memory_order_relaxed);
        g_xc2_live_res.effective_rcls.store(0, std::memory_order_relaxed);
        g_xc2_live_res.nat_mode.store(0, std::memory_order_release);
        g_xc2_live_res.patha_started = std::chrono::steady_clock::now();
        g_xc2_live_res.patha_settle_frames = 0;
        g_xc2_live_res.phase = Xc2LiveResState::Phase::WaitGuestRebuildForPathA;
        NXLOG_I("xc2", "live_res: returning to 16:9 Path A (%dp, quality=%s), waiting for guest rt_rebuild",
                g_xc2_live_res.req_pathA_h, g_xc2_live_res.req_quality_key.c_str());
    } else if (g_xc2_live_res.phase == Xc2LiveResState::Phase::WaitSettleForPathA) {
        // Wait at least 3 ticks and 60 ms after rt_rebuild was entered so f_7100844120 and the dlss_rt
        // mode-1 reconfiguration finish and any in-flight Path B frames drain on nvn-render before arming
        // NVN live scaling. Ticking here (in 0x8d9ce0, called every frame) guarantees completion even though
        // XC2 only invokes rt_rebuild once per resolution change.
        ++g_xc2_live_res.patha_settle_frames;
        const auto settle = std::chrono::steady_clock::now() - g_xc2_live_res.patha_started;
        if (g_xc2_live_res.patha_settle_frames >= 3 && settle >= std::chrono::milliseconds(60)) {
            nxrt::nvn::set_render_quality_live(g_xc2_live_res.req_pathA_h, g_xc2_live_res.req_quality_key.c_str());
            g_xc2_live_res.phase = Xc2LiveResState::Phase::Idle;
            g_xc2_live_res.has_pending.store(false, std::memory_order_release);
            NXLOG_I("xc2", "live_res: guest 16:9 rt_rebuild settled (%d ticks, %lld ms), armed NVN %dp (%s)",
                    g_xc2_live_res.patha_settle_frames,
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(settle).count()),
                    g_xc2_live_res.req_pathA_h, g_xc2_live_res.req_quality_key.c_str());
        }
    }
}

void arm_301(uint64_t main_base) {
    const RenderIntent ri = resolve_render_intent();
    g_xc2_live_res.main_base = main_base;
    g_xc2_live_res.armed = true;
    g_xc2_live_res.explicit_native_res_at_boot = (nxrt::config_get_int("xc2", "native_res", 0) > 0);
    g_xc2_live_res.explicit_scale_at_boot = !nxrt::config_get_str("gfx", "render_scale", "").empty() ||
                                            !nxrt::config_get_str("gfx", "output_scale", "").empty();
    g_xc2_live_res.nat_mode.store(ri.mode, std::memory_order_relaxed);
    g_xc2_live_res.rcls.store(ri.rcls, std::memory_order_relaxed);
    g_xc2_live_res.nat_w.store(ri.w, std::memory_order_relaxed);
    g_xc2_live_res.nat_h.store(ri.h, std::memory_order_relaxed);
    g_xc2_live_res.lock_720.store(lock_render_size(), std::memory_order_relaxed);
    if (ri.ultrawide) {
        const float init_asp = static_cast<float>(ri.uw_base_w) / static_cast<float>(ri.uw_base_h);
        xc2_note_cam_aspect(init_asp);
        g_xc2_live_res.uw_aspect.store(init_asp, std::memory_order_relaxed);
        g_xc2_live_res.uw_active.store(true, std::memory_order_relaxed);
        g_xc2_live_res.uw_ever_active.store(true, std::memory_order_relaxed);
    }

    // Unlock docked mode 5 rodata dimension pair at main+0xc346cc (default 2560x1440) so both start-up and live
    // non-16:9 transitions can update it cleanly.
    const uint64_t dim_addr = main_base + 0xc346ccULL;
    if (nxrt::mem::is_mapped(dim_addr, 8)) {
        uint32_t cur[2] = {};
        std::memcpy(cur, reinterpret_cast<const void*>(dim_addr), 8);
        if (cur[0] == 2560 && cur[1] == 1440) {
            nxrt::mem::protect(dim_addr, 8, nxrt::mem::Prot::RW);
            g_xc2_live_res.mode5_dim_writable = true;
        }
    }
    int64_t effective_rcls = ri.rcls;
    if (ri.rcls == 1) {
        effective_rcls = 0;
    } else if (ri.rcls == 3 || ri.rcls == 4) {
        effective_rcls = 2;
        if (g_xc2_live_res.mode5_dim_writable) {
            const uint32_t target_w = (ri.rcls == 4) ? static_cast<uint32_t>(ri.uw_base_w) : 1920u;
            const uint32_t target_h = (ri.rcls == 4) ? static_cast<uint32_t>(ri.uw_base_h) : 1080u;
            const uint32_t target_dims[2] = {target_w, target_h};
            std::memcpy(reinterpret_cast<void*>(dim_addr), target_dims, 8);
            NXLOG_I("xc2", "native_res: %spatched docked mode 5 base dimensions 2560x1440 -> %ux%u",
                    (ri.rcls == 4) ? "ultrawide " : "", target_w, target_h);
        }
    }
    g_xc2_live_res.effective_rcls.store(effective_rcls, std::memory_order_relaxed);

    // Always attach lightweight RT rebuild logger (logs first 8 calls or size changes) so logs confirm actual 3D resolution.
    nxrt::hook_add_entry(main_base + 0x844120, [](::Ctx* c, uint64_t, void*) -> int {
        static int last_rw = -1, last_rh = -1, last_bw = -1, last_bh = -1, count = 0;
        const int64_t cur_mode = g_xc2_live_res.nat_mode.load(std::memory_order_acquire);
        const int64_t cur_rcls = g_xc2_live_res.rcls.load(std::memory_order_relaxed);
        const int32_t cur_nat_w = g_xc2_live_res.nat_w.load(std::memory_order_relaxed);
        const uint64_t rtmgr = c->x[0];
        int32_t d[4] = {};
        bool have_dims = false;
        bool main_view = true;
        uint32_t view_idx = 0;
        bool main_rt = false;
        if (rtmgr && nxrt::mem::is_mapped(rtmgr + 8, 8)) {
            uint64_t ctx = 0;
            std::memcpy(&ctx, reinterpret_cast<const void*>(rtmgr + 8), 8);
            const bool have_view_idx = ctx_view_index(ctx, &view_idx);
            main_view = !have_view_idx || view_idx == 0;
            if (ctx && nxrt::mem::is_mapped(ctx + 0x5e0, 8)) {
                uint64_t view = 0;
                std::memcpy(&view, reinterpret_cast<const void*>(ctx + 0x5e0), 8);
                if (view && nxrt::mem::is_mapped(view + 0x18, 16)) {
                    std::memcpy(d, reinterpret_cast<const void*>(view + 0x18), 16);
                    have_dims = (d[2] > 0 && d[3] > 0);
                    main_rt = have_dims && main_view;
                    // Clamp dynamic-resolution drops BEFORE updating viewport info or logging rt_rebuild (#55),
                    // so locked 1280x720 runs never report or publish transient 1216x684 / 960x540 rungs.
                    static uint32_t g_env_pin_w = 0, g_env_pin_h = 0;
                    static bool g_env_pin_init = false;
                    if (!g_env_pin_init) {
                        g_env_pin_init = true;
                        if (const char* s = std::getenv("XC2_RENDER_SIZE_PIN")) {
                            unsigned a = 0, b = 0;
                            if (std::sscanf(s, "%ux%u", &a, &b) == 2 && a && b) { g_env_pin_w = a; g_env_pin_h = b; }
                        }
                    }
                    const uint32_t pin_w = g_env_pin_w ? g_env_pin_w : (g_xc2_live_res.lock_720.load(std::memory_order_relaxed) ? 1280u : 0u);
                    const uint32_t pin_h = g_env_pin_h ? g_env_pin_h : (g_xc2_live_res.lock_720.load(std::memory_order_relaxed) ? 720u : 0u);
                    if (main_rt && cur_mode == 0 && pin_w && d[0] > 0 && d[1] > 0 && d[0] <= 1920 && d[1] <= 1080 &&
                        (d[0] < static_cast<int32_t>(pin_w) || d[1] < static_cast<int32_t>(pin_h))) {
                        const uint32_t pinned[2] = {pin_w, pin_h};
                        std::memcpy(reinterpret_cast<void*>(view + 0x18), pinned, 8);
                        d[0] = static_cast<int32_t>(pin_w);
                        d[1] = static_cast<int32_t>(pin_h);
                    }
                    if (main_rt && d[0] > 0 && d[1] > 0) {
                        nxrt::nvn::set_game_viewport_info(static_cast<uint32_t>(d[0]), static_cast<uint32_t>(d[1]),
                                                          static_cast<uint32_t>(d[2]), static_cast<uint32_t>(d[3]),
                                                          cur_rcls >= 2, cur_mode == 1);
                    }
                    // Advance Path B -> Path A handshake to WaitSettleForPathA once rt_rebuild is entered with
                    // 1280x720 render / 3840x2160 base. Before f_7100844120 -> f_710083f280 runs, ensure Path A
                    // uses docked preset 7 (1920x1080 DLSS output) and cannot early-return leaving a stale 2560x1440
                    // (or 8x8) dlss_rt+40 target: when rtmgr+2320 is 7, f_710083f7d0 requires dlss_rt+40 to be exact
                    // base/2 (1920x1080) or it skips copying the 3D scene to the swapchain (black 3D, HUD intact).
                    if (main_rt && cur_mode == 0 && d[2] == 3840 && d[3] == 2160) {
                        bool entering_path_a = false;
                        if (d[0] <= 1288 && d[1] <= 728 &&
                            g_xc2_live_res.has_pending.load(std::memory_order_acquire)) {
                            std::lock_guard<std::mutex> lk(g_xc2_live_res.req_mu);
                            if (g_xc2_live_res.phase == Xc2LiveResState::Phase::WaitGuestRebuildForPathA) {
                                g_xc2_live_res.patha_started = std::chrono::steady_clock::now();
                                g_xc2_live_res.patha_settle_frames = 0;
                                g_xc2_live_res.phase = Xc2LiveResState::Phase::WaitSettleForPathA;
                                entering_path_a = true;
                            }
                        }
                        uint64_t dynres = 0;
                        if (nxrt::mem::is_mapped(ctx + 1520, 8)) {
                            std::memcpy(&dynres, reinterpret_cast<const void*>(ctx + 1520), 8);
                        }
                        if (entering_path_a && dynres && nxrt::mem::is_mapped(dynres + 0x40, 4)) {
                            const uint32_t preset7 = 7;
                            std::memcpy(reinterpret_cast<void*>(dynres + 0x40), &preset7, 4);
                        }
                        uint32_t cur_preset = 0;
                        if (dynres && nxrt::mem::is_mapped(dynres + 0x40, 4)) {
                            std::memcpy(&cur_preset, reinterpret_cast<const void*>(dynres + 0x40), 4);
                        }
                        if (nxrt::mem::is_mapped(rtmgr + 2316, 28)) {
                            uint64_t dlss_rt = 0;
                            std::memcpy(&dlss_rt, reinterpret_cast<const void*>(rtmgr + 2336), 8);
                            if (dlss_rt && nxrt::mem::is_mapped(dlss_rt, 88)) {
                                uint32_t cur_dm = 0, cur_tw = 0, cur_th = 0;
                                std::memcpy(&cur_dm, reinterpret_cast<const void*>(dlss_rt + 28), 4);
                                std::memcpy(&cur_tw, reinterpret_cast<const void*>(dlss_rt + 56), 4);
                                std::memcpy(&cur_th, reinterpret_cast<const void*>(dlss_rt + 60), 4);
                                const bool mismatch_1080 = (cur_preset == 7 && cur_dm == 1 && (cur_tw != 1920u || cur_th != 1080u));
                                if (entering_path_a || mismatch_1080) {
                                    const uint32_t one32 = 1;
                                    const uint32_t zero32 = 0;
                                    const uint8_t one8 = 1;
                                    if (entering_path_a) {
                                        std::memcpy(reinterpret_cast<void*>(rtmgr + 2316), &one32, 4);
                                        std::memcpy(reinterpret_cast<void*>(dlss_rt + 28), &one32, 4);
                                    }
                                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 48), &zero32, 4);
                                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 52), &zero32, 4);
                                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 64), &one8, 1);
                                }
                            }
                        }
                    }
                    if (d[0] != last_rw || d[1] != last_rh || d[2] != last_bw || d[3] != last_bh || count < 3) {
                        last_rw = d[0]; last_rh = d[1]; last_bw = d[2]; last_bh = d[3];
                        ++count;
                        char note[40] = {};
                        if (!main_view) std::snprintf(note, sizeof(note), " (secondary view=%u, ignored)", view_idx);
                        NXLOG_I("xc2", "native_res: rt_rebuild #%d render=%dx%d base=%dx%d w1=%llu%s", count, d[0], d[1], d[2], d[3],
                                static_cast<unsigned long long>(c->x[1]), note);
                    }
                }
            }
        }
        if (main_rt && cur_mode == 2 && rtmgr && nxrt::mem::is_mapped(rtmgr + 0x928, 4)) {
            const float denom = (have_dims && d[2] > 0) ? static_cast<float>(d[2]) : 3840.0f;
            const float s = (std::min)(1.0f, static_cast<float>(cur_nat_w) / denom);
            std::memcpy(reinterpret_cast<void*>(rtmgr + 0x928), &s, 4);
            // Switch dlss_rt+28 to XC2's direct-to-swapchain DLSS/FSR mode (0) with output = base (d[2] x d[3]),
            // so both 1:1 true native (4K/1440p/1080p) AND locked temporal upscaling (e.g. 1440p -> 4K) feed
            // FSR/TAAU cleanly into the full output swapchain without the spatial-blit black-screen bug.
            if (have_dims && d[2] > 0 && d[3] > 0 && nxrt::mem::is_mapped(rtmgr + 2316, 28)) {
                const uint32_t zero32 = 0;
                std::memcpy(reinterpret_cast<void*>(rtmgr + 2316), &zero32, 4);
                uint64_t dlss_rt = 0;
                std::memcpy(&dlss_rt, reinterpret_cast<const void*>(rtmgr + 2336), 8);
                if (dlss_rt && nxrt::mem::is_mapped(dlss_rt, 88)) {
                    uint32_t cur_dm = 0, cur_ow = 0, cur_oh = 0;
                    std::memcpy(&cur_dm, reinterpret_cast<const void*>(dlss_rt + 28), 4);
                    std::memcpy(&cur_ow, reinterpret_cast<const void*>(dlss_rt + 48), 4);
                    std::memcpy(&cur_oh, reinterpret_cast<const void*>(dlss_rt + 52), 4);
                    const uint32_t bw = static_cast<uint32_t>(d[2]);
                    const uint32_t bh = static_cast<uint32_t>(d[3]);
                    if (cur_dm != 0 || cur_ow != bw || cur_oh != bh) {
                        const uint8_t one8 = 1;
                        std::memcpy(reinterpret_cast<void*>(dlss_rt + 28), &zero32, 4);
                        std::memcpy(reinterpret_cast<void*>(dlss_rt + 48), &bw, 4);
                        std::memcpy(reinterpret_cast<void*>(dlss_rt + 52), &bh, 4);
                        std::memcpy(reinterpret_cast<void*>(dlss_rt + 64), &one8, 1);
                    }
                }
            }
        }
        return 0;
    });

    // Always hook display resolution class (0x8d9ce0) so live 16:9 <-> non-16:9 switches tick cleanly once per frame.
    // XC2 3.0.1 docked mode table (c_00a6.cpp:5208-5223): returning 0 selects mode 1 (3840x2160),
    // returning 1 selects mode 4 (3072x1728), returning 2 selects mode 5 (rodata at main+0xc346cc).
    nxrt::hook_add_entry(main_base + 0x8d9ce0, [](::Ctx* c, uint64_t, void*) -> int {
        xc2_tick_live_res_on_guest();
        if (g_xc2_live_res.rcls.load(std::memory_order_acquire) <= 0) return 0;
        c->x[0] = static_cast<uint64_t>(g_xc2_live_res.effective_rcls.load(std::memory_order_relaxed));
        return 1;
    });
    if (ri.rcls > 0) {
        NXLOG_I("xc2", "native_res: display res_class forced to %lld (effective %lld)",
                static_cast<long long>(ri.rcls), static_cast<long long>(effective_rcls));
    }

    // Per-frame hook on getHaltonJitter (0x83f660, x0 = dlss_rt). Installed for every native_res mode:
    // 1) mode 2 only: keep dlss_rt+28 = 0 (direct-to-swapchain output = base) even if f_710084d250 re-sets mode 1/3
    //    on a scene or display transition.
    // 2) always: zero Halton(2,3) sub-pixel projection jitter for spatial upscalers.
    nxrt::hook_add_entry(main_base + 0x83f660, [](::Ctx* c, uint64_t, void*) -> int {
        if (g_xc2_live_res.nat_mode.load(std::memory_order_acquire) == 2) {
            const uint64_t dlss_rt = c->x[0];
            if (dlss_rt && nxrt::mem::is_mapped(dlss_rt, 88)) {
                uint64_t ctx = 0;
                std::memcpy(&ctx, reinterpret_cast<const void*>(dlss_rt), 8);
                if (ctx_is_main_view(ctx) && ctx && nxrt::mem::is_mapped(ctx + 0x5e0, 8)) {
                    uint64_t view = 0;
                    std::memcpy(&view, reinterpret_cast<const void*>(ctx + 0x5e0), 8);
                    if (view && nxrt::mem::is_mapped(view + 40, 8)) {
                        int32_t bw = 0, bh = 0;
                        std::memcpy(&bw, reinterpret_cast<const void*>(view + 40), 4);
                        std::memcpy(&bh, reinterpret_cast<const void*>(view + 44), 4);
                        if (bw > 0 && bh > 0) {
                            uint32_t cur_mode = 0, cur_ow = 0, cur_oh = 0;
                            std::memcpy(&cur_mode, reinterpret_cast<const void*>(dlss_rt + 28), 4);
                            std::memcpy(&cur_ow, reinterpret_cast<const void*>(dlss_rt + 48), 4);
                            std::memcpy(&cur_oh, reinterpret_cast<const void*>(dlss_rt + 52), 4);
                            const uint32_t ubw = static_cast<uint32_t>(bw);
                            const uint32_t ubh = static_cast<uint32_t>(bh);
                            if (cur_mode != 0 || cur_ow != ubw || cur_oh != ubh) {
                                const uint32_t zero32 = 0;
                                const uint8_t one8 = 1;
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 28), &zero32, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 48), &ubw, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 52), &ubh, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 64), &one8, 1);
                                uint64_t rtmgr = 0;
                                std::memcpy(&rtmgr, reinterpret_cast<const void*>(dlss_rt + 8), 8);
                                if (rtmgr && nxrt::mem::is_mapped(rtmgr + 2316, 4)) {
                                    std::memcpy(reinterpret_cast<void*>(rtmgr + 2316), &zero32, 4);
                                }
                            }
                        }
                    }
                }
            }
        }
        if (upscaler_is_spatial()) {
            const uint64_t out = c->x[8];
            if (out && nxrt::mem::is_mapped(out, 8)) {
                const uint64_t zero = 0;
                std::memcpy(reinterpret_cast<void*>(out), &zero, 8);
            }
            return 1;
        }
        return 0;
    });

    // Mode 1 / Mode 2 hooks are always registered and gate cheaply on g_xc2_live_res.nat_mode so Path A <-> Path B
    // live transitions work without restarting.
    nxrt::hook_add_entry(main_base + 0x84d230, [](::Ctx* c, uint64_t, void*) -> int {
        const int64_t m = g_xc2_live_res.nat_mode.load(std::memory_order_acquire);
        if (m <= 0 || !rtmgr_is_main_view(c->x[0])) return 0;
        c->x[0] = (m == 1) ? 0ULL : 1ULL;
        return 1;
    });
    nxrt::hook_add_entry(main_base + 0x85f090, [](::Ctx* c, uint64_t, void*) -> int {
        const int64_t m = g_xc2_live_res.nat_mode.load(std::memory_order_acquire);
        const uint64_t obj = c->x[0];
        if (m <= 0) {
            // Returning from Path B -> Path A: clear the 2-frame debounce and restore 1280/3840 (0.333334f)
            // scale immediately so Frame N rebuilds straight to 1280x720 / 3840x2160 with zero glitch frames.
            if (g_xc2_live_res.has_pending.load(std::memory_order_acquire) && obj &&
                obj_is_main_view(g_xc2_live_res.main_base, obj)) {
                bool waiting_path_a = false;
                {
                    std::lock_guard<std::mutex> lk(g_xc2_live_res.req_mu);
                    waiting_path_a = (g_xc2_live_res.phase == Xc2LiveResState::Phase::WaitGuestRebuildForPathA);
                }
                if (waiting_path_a) {
                    if (nxrt::mem::is_mapped(obj + 1460, 2)) {
                        const uint16_t zero16 = 0;
                        std::memcpy(reinterpret_cast<void*>(obj + 1460), &zero16, 2);
                    }
                    const float third = 1280.0f / 3840.0f;
                    if (nxrt::mem::is_mapped(obj + 0x584, 8)) {
                        std::memcpy(reinterpret_cast<void*>(obj + 0x584), &third, 4);
                        std::memcpy(reinterpret_cast<void*>(obj + 0x588), &third, 4);
                    }
                    const uint64_t dynres = c->x[1];
                    if (dynres && nxrt::mem::is_mapped(dynres, 0x44)) {
                        const uint32_t zero_w = 0;
                        const uint32_t preset7 = 7;
                        std::memcpy(reinterpret_cast<void*>(dynres + 0x24), &third, 4);
                        std::memcpy(reinterpret_cast<void*>(dynres + 0x28), &third, 4);
                        std::memcpy(reinterpret_cast<void*>(dynres + 0x38), &zero_w, 4);
                        std::memcpy(reinterpret_cast<void*>(dynres + 0x3c), &zero_w, 4);
                        std::memcpy(reinterpret_cast<void*>(dynres + 0x40), &preset7, 4);
                    }
                }
            }
            return 0;
        }
        if (!obj_is_main_view(g_xc2_live_res.main_base, obj)) return 0;
        if (m == 1) {
            c->x[2] = 0;
            return 0;
        }
        const uint64_t dynres = c->x[1];
        const int32_t bw = static_cast<int32_t>(c->x[3]);
        const int32_t bh = static_cast<int32_t>(c->x[4]);
        if (!obj || bw <= 0 || bh <= 0 || !nxrt::mem::is_mapped(obj + 0x57c, 0x40)) return 0;
        // Clear the 2-frame debounce counter [obj+1460] whenever live Path B target size changed so rt_rebuild runs immediately.
        static uint32_t s_last_gen = 0;
        const uint32_t cur_gen = g_xc2_live_res.nat_scale_gen.load(std::memory_order_acquire);
        if (cur_gen != s_last_gen) {
            s_last_gen = cur_gen;
            if (nxrt::mem::is_mapped(obj + 1460, 2)) {
                const uint16_t zero16 = 0;
                std::memcpy(reinterpret_cast<void*>(obj + 1460), &zero16, 2);
            }
        }
        const int32_t tw = (std::min)(bw, g_xc2_live_res.nat_w.load(std::memory_order_relaxed)) & ~1;
        const int32_t th = (std::min)(bh, g_xc2_live_res.nat_h.load(std::memory_order_relaxed)) & ~1;
        const float sx = static_cast<float>(tw) / static_cast<float>(bw);
        const float sy = static_cast<float>(th) / static_cast<float>(bh);
        const uint8_t one_b = 1;
        const float one_f = 1.0f;
        std::memcpy(reinterpret_cast<void*>(obj + 0x57e), &one_b, 1);
        std::memcpy(reinterpret_cast<void*>(obj + 0x584), &sx, 4);
        std::memcpy(reinterpret_cast<void*>(obj + 0x588), &sy, 4);
        std::memcpy(reinterpret_cast<void*>(obj + 0x598), &one_f, 4);
        std::memcpy(reinterpret_cast<void*>(obj + 0x59c), &one_f, 4);
        c->x[2] = 1;
        if (dynres && nxrt::mem::is_mapped(dynres, 0x44)) {
            const uint32_t zero_w = 0;
            const uint32_t preset3 = 3;
            std::memcpy(reinterpret_cast<void*>(dynres + 0x00), &one_b, 1);
            std::memcpy(reinterpret_cast<void*>(dynres + 0x24), &sx, 4);
            std::memcpy(reinterpret_cast<void*>(dynres + 0x28), &sy, 4);
            std::memcpy(reinterpret_cast<void*>(dynres + 0x38), &zero_w, 4);
            std::memcpy(reinterpret_cast<void*>(dynres + 0x3c), &zero_w, 4);
            std::memcpy(reinterpret_cast<void*>(dynres + 0x40), &preset3, 4);
        }
        return 0;
    });
    // Lock dynres::update (0x7b8b30) in mode 2 so heavy scenes never step [dynres+0x38] (0..4).
    nxrt::hook_add_entry(main_base + 0x7b8b30, [](::Ctx* c, uint64_t, void*) -> int {
        if (g_xc2_live_res.nat_mode.load(std::memory_order_acquire) != 2) return 0;
        const uint64_t dynres = c->x[0];
        if (dynres && nxrt::mem::is_mapped(dynres, 0x44)) {
            const uint8_t one_b = 1;
            const uint32_t zero_w = 0;
            const uint32_t preset3 = 3;
            std::memcpy(reinterpret_cast<void*>(dynres + 0x00), &one_b, 1);
            std::memcpy(reinterpret_cast<void*>(dynres + 0x38), &zero_w, 4);
            std::memcpy(reinterpret_cast<void*>(dynres + 0x3c), &zero_w, 4);
            std::memcpy(reinterpret_cast<void*>(dynres + 0x40), &preset3, 4);
        }
        return 1;
    });
    // Ensure nvn_dlss::getPresetInputSize (0x8eab90) returns native_w x native_h in mode 2.
    nxrt::hook_add_entry(main_base + 0x8eab90, [](::Ctx* c, uint64_t, void*) -> int {
        if (g_xc2_live_res.nat_mode.load(std::memory_order_acquire) != 2) return 0;
        const uint64_t out = c->x[1];
        const int32_t bw = static_cast<int32_t>(c->x[3]);
        const int32_t bh = static_cast<int32_t>(c->x[4]);
        if (out && bw > 0 && bh > 0 && ctx_is_main_view(xc2_render_ctx(g_xc2_live_res.main_base)) && nxrt::mem::is_mapped(out, 8)) {
            const int32_t tw = (std::min)(bw, g_xc2_live_res.nat_w.load(std::memory_order_relaxed)) & ~1;
            const int32_t th = (std::min)(bh, g_xc2_live_res.nat_h.load(std::memory_order_relaxed)) & ~1;
            std::memcpy(reinterpret_cast<void*>(out), &tw, 4);
            std::memcpy(reinterpret_cast<void*>(out + 4), &th, 4);
            return 1;
        }
        return 0;
    });
    nxrt::hook_add_entry(main_base + 0x85f3c0, [](::Ctx* c, uint64_t, void*) -> int {
        const int64_t m = g_xc2_live_res.nat_mode.load(std::memory_order_acquire);
        if (m <= 0) return 0;
        const uint64_t obj = c->x[0], pw = c->x[1], ph = c->x[2];
        if (!obj_is_main_view(g_xc2_live_res.main_base, obj)) return 0;
        if (m == 1) {
            if (obj && nxrt::mem::is_mapped(obj + 0x58c, 8)) {
                const float one = 1.0f;
                std::memcpy(reinterpret_cast<void*>(obj + 0x58c), &one, 4);
                std::memcpy(reinterpret_cast<void*>(obj + 0x590), &one, 4);
            }
            return 1;
        }
        if (pw && ph && nxrt::mem::is_mapped(pw, 4) && nxrt::mem::is_mapped(ph, 4)) {
            int32_t bw = 0, bh = 0;
            std::memcpy(&bw, reinterpret_cast<const void*>(pw), 4);
            std::memcpy(&bh, reinterpret_cast<const void*>(ph), 4);
            if (bw <= 0 || bh <= 0) return 0;
            const int32_t tw = (std::min)(bw, g_xc2_live_res.nat_w.load(std::memory_order_relaxed)) & ~1;
            const int32_t th = (std::min)(bh, g_xc2_live_res.nat_h.load(std::memory_order_relaxed)) & ~1;
            std::memcpy(reinterpret_cast<void*>(pw), &tw, 4);
            std::memcpy(reinterpret_cast<void*>(ph), &th, 4);
            // Do not overwrite obj+0x58c/0x590 in mode 2: f_710085f090 already owns those fields (aligned to 4 px)
            // and overwriting them with a raw tw/bw or th/bh float triggers a spurious rt_rebuild every 2 frames
            // whenever th is not a multiple of 4 or sx != sy (thrashing DLSS/FSR network recreation).
        }
        return 1;
    });
    nxrt::hook_add_inline(main_base + 0x7cfc2c, [](::Ctx* c, uint64_t, void*) {
        if (g_xc2_live_res.nat_mode.load(std::memory_order_acquire) != 2) return;
        // s0 was 0.5f; override to native_w / base_w (e.g. 2560/3840 = 0.6667f, or 1.0f at 1:1 native).
        if (!ctx_is_main_view(c->x[19])) return;
        float denom = 3840.0f;
        if (c->x[19] && nxrt::mem::is_mapped(c->x[19] + 1504, 8)) {
            uint64_t view = 0;
            std::memcpy(&view, reinterpret_cast<const void*>(c->x[19] + 1504), 8);
            if (view && nxrt::mem::is_mapped(view + 40, 8)) {
                int32_t bdims[2] = {};
                std::memcpy(bdims, reinterpret_cast<const void*>(view + 40), 8);
                if (bdims[0] > 0) denom = static_cast<float>(bdims[0]);
            }
        }
        c->v[0].f[0] = (std::min)(1.0f, static_cast<float>(g_xc2_live_res.nat_w.load(std::memory_order_relaxed)) / denom);
    });

    // Scale & sharpen separable hexagonal DoF bokeh above 720p (#195). Always armed; no-op when rt_w <= 640 (Path A 720p).
    struct DofBokehSaved {
        uint64_t param_addr = 0;
        uint8_t orig_hlv = 0;
        float orig_pixel = 0.0f;
        bool active = false;
    };
    static thread_local DofBokehSaved g_dof_saved;
    nxrt::hook_add_entry(main_base + 0x859f80, [](::Ctx* c, uint64_t, void*) -> int {
        static std::atomic<bool> logged{false};
        const uint64_t dof_obj = c->x[0];
        if (!dof_obj || !nxrt::mem::is_mapped(dof_obj, 32)) return 0;
        uint64_t render_ctx = 0, rt_ptr = 0;
        std::memcpy(&render_ctx, reinterpret_cast<const void*>(dof_obj + 0), 8);
        std::memcpy(&rt_ptr, reinterpret_cast<const void*>(dof_obj + 24), 8);
        if (!ctx_is_main_view(render_ctx) || !rt_ptr || !nxrt::mem::is_mapped(rt_ptr + 172, 8)) return 0;
        uint32_t rt_w = 0, rt_h = 0;
        std::memcpy(&rt_w, reinterpret_cast<const void*>(rt_ptr + 172), 4);
        std::memcpy(&rt_h, reinterpret_cast<const void*>(rt_ptr + 176), 4);
        if (rt_w <= 640) return 0;
        if (!nxrt::mem::is_mapped(render_ctx + 7508, 4)) return 0;
        int32_t slot = -1;
        std::memcpy(&slot, reinterpret_cast<const void*>(render_ctx + 7508), 4);
        if (slot < 0 || slot >= 8 || !nxrt::mem::is_mapped(render_ctx + (static_cast<uint64_t>(slot) << 3) + 288, 8)) return 0;
        uint64_t x21 = 0;
        std::memcpy(&x21, reinterpret_cast<const void*>(render_ctx + (static_cast<uint64_t>(slot) << 3) + 288), 8);
        if (!x21 || !nxrt::mem::is_mapped(x21 + 538, 16)) return 0;
        uint8_t orig_hlv = 0;
        float orig_pixel = 0.0f;
        std::memcpy(&orig_hlv, reinterpret_cast<const void*>(x21 + 538), 1);
        std::memcpy(&orig_pixel, reinterpret_cast<const void*>(x21 + 544), 4);
        g_dof_saved = {x21, orig_hlv, orig_pixel, true};
        const uint8_t one = 1;
        std::memcpy(reinterpret_cast<void*>(x21 + 538), &one, 1);
        float new_pixel = orig_pixel;
        if (g_xc2_live_res.nat_mode.load(std::memory_order_acquire) == 2) {
            new_pixel = orig_pixel * (640.0f / static_cast<float>(rt_w));
            std::memcpy(reinterpret_cast<void*>(x21 + 544), &new_pixel, 4);
        }
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            NXLOG_I("xc2", "native_res: dof bokeh fix active (rt=%ux%u, hlv=%u->1, pixel=%.2f->%.2f)",
                    rt_w, rt_h, static_cast<unsigned>(orig_hlv), orig_pixel, new_pixel);
        }
        return 0;
    });
    nxrt::hook_add_entry(main_base + 0x85a830, [](::Ctx*, uint64_t, void*) -> int {
        if (g_dof_saved.active) {
            std::memcpy(reinterpret_cast<void*>(g_dof_saved.param_addr + 538), &g_dof_saved.orig_hlv, 1);
            std::memcpy(reinterpret_cast<void*>(g_dof_saved.param_addr + 544), &g_dof_saved.orig_pixel, 4);
            g_dof_saved.active = false;
        }
        return 0;
    });

    // Always hook ScnObjCam::updateViewMatrix (0xbbb0c0) so non-16:9 camera Hor+ aspect can activate and restore to 16:9 live.
    nxrt::hook_add_entry(main_base + 0xbbb0c0, [](::Ctx* c, uint64_t, void*) -> int {
        if (!g_xc2_live_res.uw_ever_active.load(std::memory_order_acquire)) return 0;
        const float want_asp = g_xc2_live_res.uw_active.load(std::memory_order_acquire)
                                   ? g_xc2_live_res.uw_aspect.load(std::memory_order_relaxed)
                                   : (16.0f / 9.0f);
        static float s_last_logged_asp = 16.0f / 9.0f;
        const uint64_t cam = c->x[0];
        if (cam) {
            for (const uint64_t off : {0x80ULL, 0x78ULL}) {
                if (!nxrt::mem::is_mapped(cam + off, 8)) continue;
                uint64_t info = 0;
                std::memcpy(&info, reinterpret_cast<const void*>(cam + off), 8);
                if (!info || !nxrt::mem::is_mapped(info + 0x200, 4)) continue;
                float asp = 0.0f;
                std::memcpy(&asp, reinterpret_cast<const void*>(info + 0x200), 4);
                if (xc2_is_known_cam_aspect(asp) && std::fabs(asp - want_asp) > 1e-4f) {
                    std::memcpy(reinterpret_cast<void*>(info + 0x200), &want_asp, 4);
                    if (std::fabs(want_asp - s_last_logged_asp) > 0.005f) {
                        s_last_logged_asp = want_asp;
                        NXLOG_I("xc2", "ultrawide: patched ScnObjCam aspect %.4f -> %.4f", asp, want_asp);
                    }
                }
            }
        }
        return 0;
    });

    if (ri.mode > 0) {
        if (ri.from_quality) {
            NXLOG_I("xc2", "native_res: armed mode %lld from [upscale] render_quality=%s (target %dx%d, res_class %lld)",
                    static_cast<long long>(ri.mode), ri.quality_key, ri.w, ri.h, static_cast<long long>(ri.rcls));
        } else {
            NXLOG_I("xc2", "native_res: armed mode %lld (target %dx%d)", static_cast<long long>(ri.mode), ri.w, ri.h);
        }
    }
}

}  // namespace xc2::display
