#include "raw_engine.h"
#include <cmath>
#include <cstdio>
#include <cstring>

// Standalone smoke test: verify_scene_dcp <resource-root> <raw-file> <ok|missing>.
// One resource tree per process: RawEngine initializes resource stores once.
int main(int argc, char** argv)
{
    if (argc != 4) return 2;
    rte_engine_options engine{};
    engine.resource_path = argv[1];
    if (rte_engine_init(&engine) != 0) return 3;
    rte_decode_options options{};
    options.struct_size = sizeof(options);
    options.scale = RTE_SCALE_3K;
    options.demosaic = RTE_DEMOSAIC_RCD;
    options.force_raw = 1;
    options.color_pipeline = RTE_COLOR_PIPELINE_SCENE_LINEAR_DNG;

    double metadata[2]{}, decoded[2]{}, transform[9]{};
    const int metadataRc = rte_raw_get_as_shot_white(argv[2], &options, metadata);
    rte_raw_session* session = nullptr;
    const int sessionRc = rte_raw_source_session_open(argv[2], &options, &session);
    if (std::strcmp(argv[3], "missing") == 0) {
        if (session) rte_raw_session_close(session);
        std::printf("DCP_RESULT metadata=%d session=%d\n", metadataRc, sessionRc);
        return metadataRc == -2 && sessionRc == -2 ? 0 : 1;
    }
    if (!session || sessionRc != 0) {
        if (session) rte_raw_session_close(session);
        std::printf("DCP_RESULT metadata=%d session=%d\n", metadataRc, sessionRc);
        return 1;
    }
    const int wbRc = rte_raw_session_get_white_balance(session, nullptr, decoded, transform);
    rte_image_buffer rgba{};
    const int finishRc = rte_raw_session_finish(session, nullptr, 0, &rgba);
    const bool ok = metadataRc == 0 && wbRc == 0 && finishRc == 0 && rgba.data && rgba.size > 0
        && std::abs(metadata[0] - decoded[0]) < 1e-9 && std::abs(metadata[1] - decoded[1]) < 1e-9;
    std::printf("DCP_RESULT metadata=%d session=%d wb=%d finish=%d xy=%.12f,%.12f output=%dx%d\n",
                metadataRc, sessionRc, wbRc, finishRc, decoded[0], decoded[1], rgba.width, rgba.height);
    rte_image_buffer_free(&rgba);
    rte_raw_session_close(session);
    return ok ? 0 : 1;
}
