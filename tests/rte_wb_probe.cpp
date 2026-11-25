// Minimal probe for the V7 RAW white-balance API. Opens each RAW and prints
// the camera as-shot white (CIE 1931 xy), the target->as-shot transform for a
// D50 target, and a neutral_white round-trip. Research/validation only.
//
//   rte_wb_probe RESOURCE_DIR RAW [RAW ...]

#include "raw_engine.h"

#include <cmath>
#include <cstdio>

static void print_matrix(const char* label, const double m[9])
{
    std::printf("    %s = [% .6f % .6f % .6f ; % .6f % .6f % .6f ; % .6f % .6f % .6f]\n",
                label, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8]);
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s RESOURCE_DIR RAW [RAW ...]\n", argv[0]);
        return 2;
    }

    rte_engine_options engine{};
    engine.resource_path = argv[1];
    if (rte_engine_init(&engine) != 0) {
        std::fprintf(stderr, "engine_init failed (resource_path=%s)\n", argv[1]);
        return 1;
    }
    std::printf("api=%d session_abi=%d\n", rte_api_version(), rte_raw_session_api_version());

    for (int i = 2; i < argc; ++i) {
        const char* file = argv[i];
        std::printf("== %s ==\n", file);

        rte_raw_session* session = nullptr;
        const int rc = rte_raw_session_open(file, nullptr, &session);
        if (rc != 0 || !session) {
            std::printf("  open failed rc=%d\n", rc);
            continue;
        }

        double as_shot[2] = {0, 0};
        double transform[9] = {0};
        const int wrc = rte_raw_session_get_white_balance(session, nullptr, as_shot, transform);
        std::printf("  get_white_balance(as-shot) rc=%d  as_shot_xy=(%.9f, %.9f)\n",
                    wrc, as_shot[0], as_shot[1]);
        if (wrc == 0) {
            print_matrix("transform(as-shot->as-shot, expect I)", transform);
        }

        // V8 stateless as-shot query: must match the session as-shot exactly
        // (same cam_mul + DCP path), but without demosaic/session creation.
        double light_as_shot[2] = {0, 0};
        const int lrc = rte_raw_get_as_shot_white(file, nullptr, light_as_shot);
        std::printf("  get_as_shot_white(stateless) rc=%d  as_shot_xy=(%.9f, %.9f)\n",
                    lrc, light_as_shot[0], light_as_shot[1]);
        if (lrc == 0 && wrc == 0) {
            const double dx = std::fabs(light_as_shot[0] - as_shot[0]);
            const double dy = std::fabs(light_as_shot[1] - as_shot[1]);
            std::printf("  as-shot parity: |dx|=%.3e |dy|=%.3e %s\n",
                        dx, dy, (dx < 1e-9 && dy < 1e-9) ? "OK" : "MISMATCH");
        }

        // Target = D50; identity means target handling is not implemented yet.
        const double d50[2] = {0.3457, 0.3585};
        double as_shot2[2] = {0, 0};
        double transform2[9] = {0};
        const int trc = rte_raw_session_get_white_balance(session, d50, as_shot2, transform2);
        std::printf("  get_white_balance(target D50) rc=%d\n", trc);
        if (trc == 0) {
            print_matrix("transform(D50->as-shot)", transform2);
        }

        // Sweep warm->cool targets. Applying T to a neutral gray shows how each
        // target re-weights channels: warm (2000K) target should push the gray
        // BLUE (b/r high); cool (50000K) should push WARM (r/b high). Near-identity
        // or constant ratios across targets => the WB transform is not effective.
        struct { const char* name; double xy[2]; } targets[] = {
            {"2000K",  {0.5267, 0.4133}},
            {"3200K",  {0.4234, 0.3990}},
            {"D65",    {0.3127, 0.3290}},
            {"15000K", {0.2548, 0.2574}},
            {"50000K", {0.2437, 0.2410}},
        };
        for (auto& tg : targets) {
            double asx[2] = {0, 0}, T[9] = {0};
            const int rc = rte_raw_session_get_white_balance(session, tg.xy, asx, T);
            if (rc != 0) { std::printf("  target %-7s rc=%d\n", tg.name, rc); continue; }
            // Apply T to neutral gray (1,1,1) in linear ProPhoto.
            const double r = T[0] + T[1] + T[2];
            const double g = T[3] + T[4] + T[5];
            const double b = T[6] + T[7] + T[8];
            std::printf("  target %-7s gray-> r=%.4f g=%.4f b=%.4f  (b/r=%.3f r/b=%.3f)\n",
                        tg.name, r, g, b, r != 0 ? b / r : 0.0, b != 0 ? r / b : 0.0);
            print_matrix("    T", T);
        }

        // neutral_white: a neutral ProPhoto triplet should map back near as-shot.
        const double neutral[3] = {16384.0, 16384.0, 16384.0};
        double white_xy[2] = {0, 0};
        const int nrc = rte_raw_session_neutral_white(session, neutral, white_xy);
        std::printf("  neutral_white(gray) rc=%d  white_xy=(%.9f, %.9f)\n",
                    nrc, white_xy[0], white_xy[1]);

        rte_raw_session_close(session);

        // Match PhotoEditor exactly: V2 SOURCE session (rte_raw_source_session_open)
        // at a resampled 4K scale. If WB query fails here (but worked for V1 above),
        // the app's preview/export sessions have no white balance -> no WB applied.
        rte_decode_options opts = {};
        opts.struct_size = sizeof(opts);
        opts.scale = RTE_SCALE_4K;
        opts.demosaic = RTE_DEMOSAIC_RCD;
        opts.force_raw = 1;
        rte_raw_session* src = nullptr;
        const int src_rc = rte_raw_source_session_open(file, &opts, &src);
        std::printf("  [source-session 4K] open rc=%d\n", src_rc);
        if (src_rc == 0 && src) {
            double sas[2] = {0, 0}, sT[9] = {0};
            const int swrc = rte_raw_session_get_white_balance(src, nullptr, sas, sT);
            std::printf("  [source-session 4K] get_white_balance(as-shot) rc=%d as_shot_xy=(%.6f, %.6f)\n",
                        swrc, sas[0], sas[1]);
            const double warm[2] = {0.5267, 0.4133};
            double sas2[2] = {0, 0}, sT2[9] = {0};
            const int swrc2 = rte_raw_session_get_white_balance(src, warm, sas2, sT2);
            std::printf("  [source-session 4K] get_white_balance(2000K) rc=%d\n", swrc2);
            if (swrc2 == 0) {
                const double r = sT2[0] + sT2[1] + sT2[2];
                const double g = sT2[3] + sT2[4] + sT2[5];
                const double b = sT2[6] + sT2[7] + sT2[8];
                std::printf("  [source-session 4K] 2000K gray-> r=%.4f g=%.4f b=%.4f (b/r=%.3f)\n",
                            r, g, b, r != 0 ? b / r : 0.0);
            }
            rte_raw_session_close(src);
        }
    }

    return 0;
}
