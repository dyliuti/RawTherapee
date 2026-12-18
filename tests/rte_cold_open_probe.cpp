#include "raw_engine.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

namespace {
using Clock = std::chrono::steady_clock;
double ms(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Hash outside timed sections. Feed the complete byte representation, not a sample.
unsigned long long fingerprint(const void* data, std::size_t bytes)
{
    const auto* p = static_cast<const unsigned char*>(data);
    std::uint64_t hash = 14695981039346656037ull;
    for (std::size_t i = 0; i < bytes; ++i) {
        hash = (hash ^ p[i]) * 1099511628211ull;
    }
    return hash;
}
}

int main(int argc, char** argv)
{
    if (argc != 4 && (argc != 5 || std::strcmp(argv[4], "--verify"))) {
        std::fprintf(stderr, "usage: %s RAW RESOURCE {2k|3k|4k|full} [--verify]\n", argv[0]);
        return 2;
    }
    rte_decode_options options{};
    options.struct_size = sizeof(options);
    options.force_raw = 1;
    options.demosaic = RTE_DEMOSAIC_RCD;
    options.color_pipeline = RTE_COLOR_PIPELINE_SCENE_LINEAR_DNG;
    if (!std::strcmp(argv[3], "2k")) options.scale = RTE_SCALE_2K;
    else if (!std::strcmp(argv[3], "3k")) options.scale = RTE_SCALE_3K;
    else if (!std::strcmp(argv[3], "4k")) options.scale = RTE_SCALE_4K;
    else if (!std::strcmp(argv[3], "full")) options.scale = RTE_SCALE_FULL;
    else return 2;

    const auto start = Clock::now();
    rte_engine_options engine{};
    engine.resource_path = argv[2];
    const int init = rte_engine_init(&engine);
    const auto opened = Clock::now();
    if (init) {
        std::fprintf(stderr, "engine init: %d\n", init);
        return 1;
    }
    rte_raw_session* handle = nullptr;
    const int rc = rte_raw_source_session_open(argv[1], &options, &handle);
    const double openMs = ms(opened);
    std::unique_ptr<rte_raw_session, decltype(&rte_raw_session_close)> owner(handle, rte_raw_session_close);
    if (rc || !handle) {
        std::fprintf(stderr, "scene-linear RAW open: %d\n", rc);
        return 1;
    }
    const auto publish = Clock::now();
    rte_raw_session_dimensions dims{};
    dims.struct_size = sizeof(dims);
    rte_linear_rgb_view view{};
    view.struct_size = sizeof(view);
    rte_raw_color_context color{};
    color.struct_size = sizeof(color);
    rte_reference_noise_model noise{};
    noise.struct_size = sizeof(noise);
    if (rte_raw_session_get_dimensions(handle, &dims) || rte_raw_session_get_linear(handle, &view) ||
        rte_raw_session_get_reference_noise_model(handle, &noise) ||
        rte_raw_session_get_color_context(handle, nullptr, &color) || !color.scene_linear) {
        std::fprintf(stderr, "source metadata unavailable\n");
        return 1;
    }
    const double publishMs = ms(publish);
    std::printf("COLD init_ms=%.3f open_ms=%.3f query_ms=%.3f native=%ux%u retained=%ux%u scale=%.9f\n",
                std::chrono::duration<double, std::milli>(opened - start).count(), openMs, publishMs,
                dims.native_width, dims.native_height, view.width, view.height, dims.resolution_scale);
    if (argc == 5) {
        const double xy[2] = {0.32, 0.33};
        rte_linear_rgb_view white{};
        white.struct_size = sizeof(white);
        rte_image_buffer rgba{}, whiteRgba{};
        struct FreeBuffers {
            rte_image_buffer& a;
            rte_image_buffer& b;
            ~FreeBuffers() { rte_image_buffer_free(&a); rte_image_buffer_free(&b); }
        } freeBuffers{rgba, whiteRgba};
        if (rte_raw_session_render_at_white(handle, xy, &white) ||
            rte_raw_session_finish(handle, nullptr, 0, &rgba) ||
            rte_raw_session_finish(handle, white.data, white.count, &whiteRgba)) {
            std::fprintf(stderr, "render-at-white/finish failed\n");
            return 1;
        }
        std::printf("VERIFY linear=%016llx white=%016llx rgba=%ux%u:%016llx white_rgba=%ux%u:%016llx\n",
                    fingerprint(view.data, view.count * sizeof(float)),
                    fingerprint(white.data, white.count * sizeof(float)),
                    unsigned(rgba.width), unsigned(rgba.height), fingerprint(rgba.data, rgba.size),
                    unsigned(whiteRgba.width), unsigned(whiteRgba.height), fingerprint(whiteRgba.data, whiteRgba.size));
    }
}
