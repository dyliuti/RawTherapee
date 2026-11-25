// Render a RAW at a grid of ABSOLUTE (temperature K, tint) via the V9
// render-at-white path, for visual/numeric comparison against pomraw_cli.
// Mapping (K,tint)->xy uses the SAME color-SDK TempTint the app uses, so the
// comparison reflects what PhotoEditor actually shows.
//
//   rte_wb_render RESOURCE_DIR INPUT.CR3 OUTDIR [scale]
//     scale: 0=full(default) 1=4k 2=3k 3=2k
//
// Writes OUTDIR/ours_<K>_<tint>.png and prints per-combo mean RGB + b/r.

#include "raw_engine.h"
#include "expcomp_sdk/temptint.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static bool renderOne(rte_raw_session* src, int K, int tint, const std::string& outPath)
{
    double xy[2] = {0, 0};
    if (!TempTint::TemperatureTintToXy(double(K), double(tint), xy)) {
        std::printf("  K=%d tint=%d: TemperatureTintToXy failed\n", K, tint);
        return false;
    }
    rte_linear_rgb_view view = {};
    view.struct_size = sizeof(view);
    const int rrc = rte_raw_session_render_at_white(src, xy, &view);
    if (rrc != 0 || !view.data) {
        std::printf("  K=%d tint=%d: render_at_white rc=%d (xy=%.4f,%.4f)\n", K, tint, rrc, xy[0], xy[1]);
        return false;
    }
    // Linear ProPhoto plane mean (nominal white 65535), BEFORE tone — localizes
    // whether a channel is already crushed by WB/color-matrix vs by the tone.
    {
        const float* lp = view.data;
        const uint64_t ln = view.count / 3;
        double lr = 0, lg = 0, lb = 0;
        for (uint64_t i = 0; i < ln; ++i) { lr += lp[i*3]; lg += lp[i*3+1]; lb += lp[i*3+2]; }
        std::printf("  K=%5d tint=%4d linearProPhoto mean=(%.1f,%.1f,%.1f) /65535 b/r=%.3f\n",
                    K, tint, lr/ln, lg/ln, lb/ln, lr > 0 ? lb / lr : 0.0);
    }
    rte_image_buffer img = {};
    const int frc = rte_raw_session_finish(src, view.data, view.count, &img);
    if (frc != 0 || !img.data || img.width <= 0 || img.height <= 0) {
        std::printf("  K=%d tint=%d: finish rc=%d\n", K, tint, frc);
        rte_image_buffer_free(&img);
        return false;
    }
    // img.data is RGBA8, width*height*4.
    const unsigned char* p = static_cast<const unsigned char*>(img.data);
    const long n = long(img.width) * long(img.height);
    double sr = 0, sg = 0, sb = 0;
    for (long i = 0; i < n; ++i) { sr += p[i * 4]; sg += p[i * 4 + 1]; sb += p[i * 4 + 2]; }
    const double mr = sr / n, mg = sg / n, mb = sb / n;
    // Write RGB (drop alpha) PNG.
    std::vector<unsigned char> rgb(size_t(n) * 3);
    for (long i = 0; i < n; ++i) { rgb[i * 3] = p[i * 4]; rgb[i * 3 + 1] = p[i * 4 + 1]; rgb[i * 3 + 2] = p[i * 4 + 2]; }
    const int wok = stbi_write_png(outPath.c_str(), img.width, img.height, 3, rgb.data(), img.width * 3);
    std::printf("  K=%5d tint=%4d xy=(%.4f,%.4f) meanRGB=(%.1f,%.1f,%.1f) b/r=%.3f -> %s %s\n",
                K, tint, xy[0], xy[1], mr, mg, mb, mr > 0 ? mb / mr : 0.0,
                outPath.c_str(), wok ? "" : "(WRITE FAILED)");
    rte_image_buffer_free(&img);
    return wok != 0;
}

int main(int argc, char** argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s RESOURCE_DIR INPUT.CR3 OUTDIR [scale 0=full 1=4k 2=3k 3=2k]\n", argv[0]);
        return 2;
    }
    const char* resource = argv[1];
    const char* input = argv[2];
    const std::string outdir = argv[3];
    const int scale = argc > 4 ? std::atoi(argv[4]) : 0;

    rte_engine_options engine{};
    engine.resource_path = resource;
    if (rte_engine_init(&engine) != 0) {
        std::fprintf(stderr, "engine_init failed (resource=%s)\n", resource);
        return 1;
    }
    std::printf("api=%d session_abi=%d\n", rte_api_version(), rte_raw_session_api_version());

    rte_decode_options opts = {};
    opts.struct_size = sizeof(opts);
    opts.scale = static_cast<rte_scale_mode>(scale);
    opts.demosaic = RTE_DEMOSAIC_RCD;
    opts.force_raw = 1;
    rte_raw_session* src = nullptr;
    const int src_rc = rte_raw_source_session_open(input, &opts, &src);
    if (src_rc != 0 || !src) {
        std::fprintf(stderr, "source_session_open failed rc=%d\n", src_rc);
        return 1;
    }

    const int temps[] = {2000, 2800, 4000, 5688, 8000, 15000};
    const int tints[] = {-60, -30, 0, 30, 60};
    for (int K : temps) {
        for (int t : tints) {
            char name[256];
            std::snprintf(name, sizeof(name), "%s/ours_%d_%d.png", outdir.c_str(), K, t);
            renderOne(src, K, t, name);
        }
    }
    rte_raw_session_close(src);
    return 0;
}
