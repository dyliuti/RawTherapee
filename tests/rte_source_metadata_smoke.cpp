// Standalone native regression; link with the engine like rte_session_smoke.
// Usage: rte_source_metadata_smoke RESOURCE_DIRECTORY [RAW_FILE]
// Default fixture: /Users/yanminwei/Pictures/1Sony-a7C.ARW
// The reference source open intentionally DOES load pixels; the query must not.
#include "raw_engine.h"
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <stdexcept>

static_assert(RTE_API_VERSION == 2 && RTE_RAW_SESSION_API_VERSION == 6, "ABI versions");
static_assert(sizeof(rte_raw_source_metadata) == 12, "metadata ABI");
static_assert(offsetof(rte_raw_source_metadata, native_width) == 4
              && offsetof(rte_raw_source_metadata, native_height) == 8, "metadata layout");
static_assert(sizeof(rte_raw_session_dimensions) == 32, "V4 geometry ABI unchanged");
#if UINTPTR_MAX == UINT64_MAX
static_assert(sizeof(rte_decode_options) == 32 && sizeof(rte_lens_options) == 48
              && sizeof(rte_linear_rgb_view) == 40
              && sizeof(rte_reference_noise_model) == 936, "ABI5 layouts unchanged");
#endif

void check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

struct Session {
    rte_raw_session* value = nullptr;
    ~Session() { rte_raw_session_close(value); }
};

void rejected(const char* filename, const rte_decode_options* options, int expected)
{
    struct Extended {
        rte_raw_source_metadata value;
        unsigned char tail[16];
    } out;
    std::memset(&out, 0xa5, sizeof(out));
    out.value.struct_size = sizeof(out);
    check(rte_raw_source_get_metadata(filename, options, &out.value) == expected,
          "wrong metadata error code");
    check(out.value.struct_size == sizeof(out) && !out.value.native_width
          && !out.value.native_height, "failure published partial metadata");
    for (auto c : out.tail) check(c == 0xa5, "failure overwrote larger tail");
    if (options) {
        Session session;
        check(rte_raw_source_session_open(filename, options, &session.value) == expected
              && !session.value, "option validation differs from source open");
    }
}

int main(int argc, char** argv)
{
    if (argc < 2 || argc > 3) {
        std::cerr << "Usage: rte_source_metadata_smoke RESOURCE_DIRECTORY [RAW_FILE]\n";
        return 2;
    }
    const char* raw = argc == 3 ? argv[2] : "/Users/yanminwei/Pictures/1Sony-a7C.ARW";
    try {
        check(rte_raw_session_api_version() == 6 && rte_api_version() == 2, "wrong library");
        rejected(raw, nullptr, -2); // must run in a fresh process before init
        rte_engine_options engine{};
        engine.resource_path = argv[1];
        check(rte_engine_init(&engine) == 0, "init failed");
        rejected(nullptr, nullptr, -1);
        rejected("", nullptr, -1);
        rejected("/no-such-rte-source-metadata-file.ARW", nullptr, -2);
        check(rte_raw_source_get_metadata(raw, nullptr, nullptr) == -1, "null output accepted");

        // Every byte size below the known struct, including partial fields.
        for (uint32_t size = 0; size < sizeof(rte_raw_source_metadata); ++size) {
            alignas(rte_raw_source_metadata) unsigned char storage[32];
            std::memset(storage, 0xa5, sizeof(storage));
            std::memcpy(storage, &size, sizeof(size));
            auto* out = reinterpret_cast<rte_raw_source_metadata*>(storage);
            check(rte_raw_source_get_metadata(raw, nullptr, out) == -1, "small output accepted");
            check(out->struct_size == size, "struct_size overwritten");
            for (size_t i = sizeof(size); i < sizeof(storage); ++i) {
                check(storage[i] == (i < size ? 0 : 0xa5), "small output canary/clear");
            }
        }
        rte_decode_options good{};
        good.struct_size = sizeof(good);
        auto bad = good;
        bad.struct_size--;
        rejected(raw, &bad, -1);
        bad = good; bad.scale = static_cast<rte_scale_mode>(999);
        rejected(raw, &bad, -2);
        for (int value : {-1, RTE_DEMOSAIC_NONE + 1}) {
            bad = good; bad.demosaic = value; rejected(raw, &bad, -1);
        }
        bad = good; bad.force_raw = 2; rejected(raw, &bad, -1);
        for (int index : {0, 1}) {
            bad = good; bad.reserved[index] = 1; rejected(raw, &bad, -1);
        }
        rte_lens_options lens{};
        rte_lens_options_default(&lens);
        bad = good; bad.lens = &lens;
        auto rejectLens = [&](auto mutate) {
            rte_lens_options_default(&lens);
            mutate();
            rejected(raw, &bad, -1);
        };
        rejectLens([&] { --lens.struct_size; });
        rejectLens([&] { lens.mode = static_cast<rte_lens_mode>(99); });
        rejectLens([&] { lens.enable_distortion = 2; });
        rejectLens([&] { lens.enable_vignette = -1; });
        rejectLens([&] { lens.distortion_amount = 201; });
        rejectLens([&] { lens.vignette_amount = -1; });
        rejectLens([&] { lens.mode = RTE_LENS_MANUAL; }); // missing names

        rte_raw_source_metadata metadata{};
        metadata.struct_size = sizeof(metadata);
        check(rte_raw_source_get_metadata(raw, nullptr, &metadata) == 0, "metadata query failed");
        check(metadata.native_width && metadata.native_height, "empty metadata");
        // Lens effects happen after stage_init, so valid overrides do not change
        // native geometry. Matching a manual lens is not a metadata prerequisite.
        for (auto mode : {RTE_LENS_OFF, RTE_LENS_AUTO, RTE_LENS_MANUAL}) {
            rte_lens_options_default(&lens);
            lens.mode = mode;
            lens.camera_make = "Sony";
            lens.camera_model = "ILCE-7C";
            lens.lens_name = "metadata geometry test";
            auto options = good; options.lens = &lens;
            rte_raw_source_metadata other{};
            other.struct_size = sizeof(other);
            check(rte_raw_source_get_metadata(raw, &options, &other) == 0
                  && !std::memcmp(&metadata, &other, sizeof(other)), "lens changed native size");
        }
        for (auto scale : {RTE_SCALE_FULL, RTE_SCALE_4K, RTE_SCALE_3K, RTE_SCALE_2K}) {
            auto options = good; options.scale = scale;
            rte_raw_source_metadata other{};
            other.struct_size = sizeof(other);
            check(rte_raw_source_get_metadata(raw, &options, &other) == 0
                  && !std::memcmp(&metadata, &other, sizeof(other)), "metadata used preview size");
        }
        struct Extended {
            rte_raw_source_metadata value;
            unsigned char tail[16];
        } extended;
        std::memset(&extended, 0xa5, sizeof(extended));
        extended.value.struct_size = sizeof(extended);
        check(rte_raw_source_get_metadata(raw, nullptr, &extended.value) == 0
              && extended.value.struct_size == sizeof(extended)
              && extended.value.native_width == metadata.native_width
              && extended.value.native_height == metadata.native_height, "large output failed");
        for (auto c : extended.tail) check(c == 0xa5, "success overwrote larger tail");

        Session source;
        check(rte_raw_source_session_open(raw, &good, &source.value) == 0, "FULL source open failed");
        rte_raw_session_dimensions geometry{};
        geometry.struct_size = sizeof(geometry);
        check(rte_raw_session_get_dimensions(source.value, &geometry) == 0, "geometry query failed");
        rte_linear_rgb_view view{};
        view.struct_size = sizeof(view);
        check(rte_raw_session_get_linear(source.value, &view) == 0, "FULL source view failed");
        check(metadata.native_width == geometry.native_width
              && metadata.native_height == geometry.native_height
              && metadata.native_width == geometry.retained_width
              && metadata.native_height == geometry.retained_height
              && metadata.native_width == view.width && metadata.native_height == view.height
              && geometry.resolution_scale == 1, "metadata != FULL source geometry");
        // Do not compare to finish/decode output: EXIF crop can change its size.
        std::cout << "PASS metadata == FULL source geometry: "
                  << metadata.native_width << 'x' << metadata.native_height << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
