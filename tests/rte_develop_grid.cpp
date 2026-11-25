// Faithful "ours" renderer: drives the SAME path the app uses for RAW absolute
// white balance — imgdecode RawSession + color SDK DevelopRawSession (which does
// render-at-white + BuildSelfToneRgba), NOT the engine's own finish. Denoise is
// left noop to isolate WB + tone for comparison against pomraw_cli.
//
//   rte_develop_grid RESOURCE_DIR INPUT.CR3 OUTDIR [scale 0=full 1=4k]
//
// Writes OUTDIR/ours_<K>_<tint>.png and prints mean RGB + b/r per combo.

#include "raw_engine.h"
#include "rawimport/raw_session.h"
#include "expcomp_sdk/rte_session_develop.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

static void developOne(const rawimport::SessionSource& src, int K, int tint, const std::string& out)
{
    expcomp::RawSessionDevelopRequest req;
    req.denoise.enabled = false;            // noop -> WB + self-tone only
    req.grade.wbMode = expcomp::RawGradeConfig::RawWbMode::Custom;
    req.grade.absTempK = float(K);
    req.grade.absTint = float(tint);
    req.grade.wbRerender = (std::getenv("PMG_RAW_GRID_RERENDER") == nullptr) ||
                           (std::atoi(std::getenv("PMG_RAW_GRID_RERENDER")) != 0);
    // PMG_RAW_GRID_RERENDER=0 → 走 DCP 一致的 3x3 (getRawWhiteBalance) 验证 solution 1；默认 1=render-at-white。
    expcomp::RawSessionDevelopResult res;
    const auto st = expcomp::DevelopRawSession(src, req, res);
    if (st != rawimport::SessionStatus::Ok || !res.rgba.pixels || res.rgba.width <= 0) {
        std::printf("  K=%5d tint=%4d: DevelopRawSession failed (status=%d)\n", K, tint, int(st));
        return;
    }
    const unsigned char* p = res.rgba.pixels.get();
    const long n = long(res.rgba.width) * long(res.rgba.height);
    double sr = 0, sg = 0, sb = 0;
    std::vector<unsigned char> rgb(size_t(n) * 3);
    for (long i = 0; i < n; ++i) {
        sr += p[i * 4]; sg += p[i * 4 + 1]; sb += p[i * 4 + 2];
        rgb[i * 3] = p[i * 4]; rgb[i * 3 + 1] = p[i * 4 + 1]; rgb[i * 3 + 2] = p[i * 4 + 2];
    }
    const double mr = sr / n, mg = sg / n, mb = sb / n;
    stbi_write_png(out.c_str(), res.rgba.width, res.rgba.height, 3, rgb.data(), res.rgba.width * 3);
    std::printf("  K=%5d tint=%4d asShot=(%.0fK,%.0f) meanRGB=(%.1f,%.1f,%.1f) b/r=%.3f -> %s\n",
                K, tint, res.as_shot_temp_k, res.as_shot_tint, mr, mg, mb, mr > 0 ? mb / mr : 0.0, out.c_str());
}

int main(int argc, char** argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s RESOURCE_DIR INPUT.CR3 OUTDIR [scale 0=full 1=4k]\n", argv[0]);
        return 2;
    }
    const std::string outdir = argv[3];
    const int scale = argc > 4 ? std::atoi(argv[4]) : 1;

    rte_engine_options engine{};
    engine.resource_path = argv[1];
    if (rte_engine_init(&engine) != 0) { std::fprintf(stderr, "engine_init failed\n"); return 1; }
    std::printf("api=%d session_abi=%d\n", rte_api_version(), rte_raw_session_api_version());

    rawimport::SessionOpenRequest open;
    open.filename = argv[2];
    open.scale = scale;
    open.demosaic = 3; // RCD
    open.force_raw = true;
    std::shared_ptr<rawimport::RawSession> session;
    if (rawimport::RawSession::Open(open, session) != rawimport::SessionStatus::Ok || !session) {
        std::fprintf(stderr, "RawSession::Open failed\n");
        return 1;
    }

    const int temps[] = {2000, 2800, 4000, 5688, 8000, 15000};
    const int tints[] = {-60, -30, 0, 30, 60};
    for (int K : temps)
        for (int t : tints) {
            char name[256];
            std::snprintf(name, sizeof(name), "%s/ours_%d_%d.png", outdir.c_str(), K, t);
            developOne(*session, K, t, name);
        }
    return 0;
}
