// 见 scene_linear_levels.h。编排对应 ppp pomraw/src/raw_decoder.cpp:4493-5065, 5180-5269, 5395-5416，
// raw_linearization.cpp:44-130。
#include "scene_linear_levels.h"

#include "pomraw/camera_compat.h"
#include "tiff_metadata_reader.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <numeric>
#include <optional>
#include <string_view>
#include <unordered_set>

namespace pomraw {
namespace {

using ppp_compat::Rect;
using ppp_compat::TiffMetadataReader;
using ppp_compat::trimmed_ascii;

struct FujiRawExposureBias {
    double ev = 0.0;
    std::uint16_t tag = 0;
};

// ppp RawNegative 中这些规则函数读取的字段子集（同名）。
struct RawNegative {
    int iso = 0;
    int rawBitDepth = 0;
    int rawWidth = 0;
    bool hasSonyRawFileType = false;
    int sonyRawFileType = 0;
    bool hasSonyDngWhiteLevel = false;
    std::uint32_t sonyDngWhiteLevel = 0;
    int sonyRawIfdSamplesPerPixel = 0;
    int sonyRawIfdBitsPerSample = 0;
    int sonyRawIfdPhotometric = 0;
    std::uint32_t sonyMakerBlack0 = 0;
    bool hasSonyReferenceWhite = false;
    double sonyReferenceWhite = 0.0;
    bool hasPanasonicLinearityLimits = false;
    std::array<std::uint32_t, 3> panasonicLinearityLimits{{0, 0, 0}};
    bool hasPanasonicBitsPerSample = false;
    int panasonicBitsPerSample = 0;
};

std::string lower_extension(const std::string& path) {
    const auto dot = path.find_last_of('.');
    std::string e = dot == std::string::npos ? std::string() : path.substr(dot);
    for (char& c : e) c = char(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

std::optional<std::uint16_t> tiff_unsigned_short_tag(const std::string& path, std::uint16_t tag) {
    return TiffMetadataReader(path).unsigned_short_tag(tag);
}

std::optional<std::uint16_t> rw2_unsigned_short_tag(const std::string& path, std::uint16_t tag) {
    return TiffMetadataReader(path, true).unsigned_short_tag(tag);
}

#include "raw_decoder_rules.inc"

// 线性化白电平（ppp raw_decoder.cpp:4669-4991；ImageMaximumWithMinimum 需要整幅原始数据，此处不提供，
// 该类规则失败即回到 legacy 解析）。
std::optional<std::uint32_t> ResolveWhite(const CameraConfig& cameraConfig, const ppp_compat::LevelInputs& in,
                                          const RawNegative& out, const std::string& formatFamily,
                                          const std::string& builderMode, const std::optional<std::uint32_t>& specular,
                                          const std::optional<std::uint32_t>& normal) {
    const CameraConfig* whiteConfig = &cameraConfig;
    if (const CameraBuilderAlias* alias = find_camera_builder_alias(cameraConfig.canonicalCamera)) {
        if (const CameraConfig* twin = find_camera_config("", alias->primary)) whiteConfig = twin;
    }
    std::optional<std::uint32_t> white;
    if (!whiteConfig->linearizationWhiteRules.empty()) {
        LinearizationWhiteInputs wi;
        wi.formatFamily = formatFamily;
        wi.mode = builderMode;
        wi.iso = out.iso;
        wi.rawBitDepth = out.rawBitDepth;
        wi.rawWidth = in.rawWidth;
        wi.rawHeight = in.rawHeight;
        wi.colorDataSpecularWhiteLevel = specular;
        wi.colorDataNormalWhiteLevel = normal;
        wi.canonHighlightTonePriority = in.canonHighlightTonePriority;
        if (out.hasSonyDngWhiteLevel) wi.dngWhiteLevel = out.sonyDngWhiteLevel;
        if (out.hasSonyRawFileType) wi.sonyRawFileType = out.sonyRawFileType;
        white = resolve_linearization_white(*whiteConfig, wi);
    } else if (formatFamily == "sony_arw") {
        white = resolve_sony_arw_linearization_white(*whiteConfig, out);
    } else if (formatFamily == "panasonic_raw") {
        white = resolve_panasonic_linearization_white(*whiteConfig, out);
        if (!white) white = resolve_linearization_white(*whiteConfig, out.iso, out.rawBitDepth);
    } else if (formatFamily == "samsung_raw") {
        TiffMetadataReader reader(in.path);
        white = resolve_samsung_linearization_white(*whiteConfig, out.iso, reader.samsung_smart_range().value_or(false));
        if (!white) white = resolve_linearization_white(*whiteConfig, out.iso, out.rawBitDepth);
    } else if (formatFamily == "olympus_raw") {
        white = resolve_olympus_linearization_white(
            *whiteConfig, in.olympusSensorCalibration[0] > 0 ? std::uint32_t(in.olympusSensorCalibration[0]) : 0u);
        if (!white) white = resolve_linearization_white(*whiteConfig, out.iso, out.rawBitDepth);
    } else if (formatFamily == "pentax_raw") {
        white = resolve_pentax_linearization_white(
            *whiteConfig, in.linearMax[0] > 0 ? std::uint32_t(in.linearMax[0]) : 0u);
        if (!white) white = resolve_linearization_white(*whiteConfig, out.iso, out.rawBitDepth);
    } else if (formatFamily == "kodak_raw_secondary") {
        white = resolve_kodak_secondary_linearization_white(*whiteConfig);
        if (!white) white = resolve_linearization_white(*whiteConfig, out.iso, out.rawBitDepth);
    } else {
        white = resolve_linearization_white(*whiteConfig, out.iso, out.rawBitDepth);
    }
    if (!white) {
        const std::string& expression = whiteConfig->linearizationWhiteExpression;
        unsigned tabled = 0, plain = 0;
        if (!expression.empty() && expression.find_first_not_of("0123456789") == std::string::npos)
            white = static_cast<std::uint32_t>(std::stoul(expression));
        else if (std::sscanf(expression.c_str(), "linearization_table ? %u : %u", &tabled, &plain) == 2)
            white = plain;
    }
    if (!white) {
        for (const ProvedConstantWhite& proved : kProvedConstantWhites)
            if (whiteConfig->canonicalCamera == proved.camera) {
                white = proved.white;
                break;
            }
    }
    if (out.iso == 50) {
        if (cameraConfig.canonicalCamera == "LEICA Q2") white = 11500u;
        else if (cameraConfig.canonicalCamera == "LEICA SL2-S") white = 9000u;
    }
    return white;
}

// BaselineExposure（ppp raw_decoder.cpp:4536-4667 与 Fuji 4993-5061）。
std::optional<float> ResolveBaselineExposure(const CameraConfig& cfg, const ppp_compat::LevelInputs& in,
                                             const RawNegative& out, const std::string& formatFamily,
                                             const std::string& builderMode,
                                             const std::optional<std::uint32_t>& specular,
                                             const std::optional<std::uint32_t>& normal) {
    if (!cfg.defaultExposureEv.has_value()) return std::nullopt;
    const float baseDefault = *cfg.defaultExposureEv;
    float ev = baseDefault;
    BaselineExposureInputs bi;
    bi.formatFamily = formatFamily;
    bi.mode = builderMode;
    bi.iso = out.iso;
    if (formatFamily == "sony_arw") {
        if (const auto v = tiff_unsigned_short_tag(in.path, 0x7316u)) bi.sonyTag7316 = *v;
    }
    if (in.olympusSensorCalibration[1] > 0)
        bi.olympusSensorCalibration1 = std::uint32_t(in.olympusSensorCalibration[1]);
    {
        std::array<double, 4> blacks{{0, 0, 0, 0}};
        bool all = true;
        for (int c = 0; c < 4 && all; ++c) {
            if (in.canonChannelBlack[c] > 0) blacks[c] = in.canonChannelBlack[c];
            else if (in.canonAverageBlack > 0) blacks[c] = in.canonAverageBlack;
            else all = false;
        }
        if (all) {
            bi.canonChannelBlacks = blacks;
            bi.hasCanonChannelBlacks = true;
        }
    }
    bi.colorDataSpecularWhiteLevel = specular;
    bi.colorDataNormalWhiteLevel = normal;
    // HTP：优先读 MakerNote（LightingOpt / CustomFunctions2 0x0203），读不到时退回 LibRaw 字段。
    int htp = in.canonHighlightTonePriority != 0 ? 1 : 0;
    if (formatFamily.rfind("canon_", 0) == 0) {
        if (const auto parsed = canon_highlight_tone_priority_byte(in.path)) htp = *parsed;
    }
    bi.canonHighlightTonePriority = htp;
    double shadowScale = 1.0;
    if (formatFamily.rfind("canon_", 0) == 0) {
        const CanonHighlightTonePriorityTerm term = resolve_canon_highlight_tone_priority_term(htp);
        if (term.applies) {
            ev = quantize_baseline_exposure(ev + term.deltaEv);
            shadowScale = term.shadowScale;
        }
    }
    bi.shadowScale = shadowScale;
    bi.baselineExposureEv = ev;
    if (const auto outcome = resolve_baseline_exposure_outcome(cfg, bi))
        ev = quantize_baseline_exposure(ev + outcome->deltaEv);
    if (formatFamily == "fuji_raw") {
        static constexpr std::uint32_t kIds[] = {
            0x0ab, 0x0ac, 0x0b3, 0x0b7, 0x0b8, 0x0ba, 0x0bf, 0x0c0, 0x0c2, 0x0c3, 0x0c4, 0x0c5,
            0x0c6, 0x0c8, 0x0cf, 0x0d0, 0x0d1, 0x0d4, 0x0d5, 0x0d6, 0x0d7, 0x0d8, 0x0d9, 0x0da,
            0x0db, 0x0de, 0x0df, 0x0e0, 0x0e1, 0x0e2, 0x0e3, 0x0e4, 0x0e5, 0x0e6, 0x0e7,
        };
        const bool admitted = std::any_of(cfg.internalModelIds.begin(), cfg.internalModelIds.end(), [](std::uint32_t id) {
            return std::find(std::begin(kIds), std::end(kIds), id) != std::end(kIds);
        });
        if (admitted) {
            if (const auto bias = read_fuji_raw_exposure_bias(in.path))
                ev = fuji_baseline_exposure_from_adapter(ev, bias->ev);
        }
    }
    return ev;
}

} // namespace
} // namespace pomraw

namespace ppp_compat {

SceneLinearLevels ResolveSceneLinearLevels(const LevelInputs& in) {
    using namespace pomraw;
    SceneLinearLevels r;
    const CameraConfig* cfg = find_camera_config(in.make, in.model, read_raw_exif_model(in.path));
    const std::string formatFamily = resolve_format_family(in.path, cfg);
    const std::string mode = resolve_builder_mode(formatFamily, cfg, false);
    r.formatFamily = formatFamily;
    r.builderMode = mode;

    RawNegative out;
    out.iso = in.iso;
    out.rawBitDepth = in.rawBitDepth;
    out.rawWidth = in.rawWidth;
    if (formatFamily == "nikon_nef") {
        if (const auto nominal = read_nikon_nominal_iso(in.path)) out.iso = *nominal;
    }
    const bool sonyRgb = in.sonyYcbcr && in.preDemosaiced && !in.dng;
    if (formatFamily == "sony_arw" || sonyRgb) {
        TiffMetadataReader reader(in.path);
        if (sonyRgb) {
            // 0x7039 = as-shot gain / gain already applied during encoding.
            // If the optional ratio is absent/invalid, assume unity residual,
            // never apply the full as-shot gain a second time.
            const auto ratio = reader.rational_triple(0x7039u)
                .value_or(std::array<double, 3>{{1, 1, 1}});
            if (std::all_of(in.asShotGain.begin(), in.asShotGain.end(),
                            [](double x) { return x > 0 && std::isfinite(x); })) {
                r.hasBakedWb = true;
                for (int c = 0; c < 3; ++c) {
                    r.bakedGain[c] = (in.asShotGain[c] / in.asShotGain[1]) * (ratio[1] / ratio[c]);
                }
            }
        }
        if (const auto wl = reader.dng_white_level_tag()) {
            out.sonyDngWhiteLevel = *wl;
            out.hasSonyDngWhiteLevel = true;
        }
        if (const auto info = reader.sony_raw_ifd_info()) {
            out.sonyRawIfdSamplesPerPixel = info->samplesPerPixel;
            out.sonyRawIfdBitsPerSample = info->bitsPerSample;
            out.sonyRawIfdPhotometric = info->photometric;
            out.sonyMakerBlack0 = info->makerBlack0;
            out.sonyReferenceWhite = info->referenceWhite;
            out.hasSonyReferenceWhite = info->hasReferenceWhite;
        }
        if (const auto ftype = tiff_unsigned_short_tag(in.path, 0x7000u)) {
            out.sonyRawFileType = int(*ftype);
            out.hasSonyRawFileType = true;
        }
    }
    if (formatFamily == "panasonic_raw") {
        const auto lr = rw2_unsigned_short_tag(in.path, 0x000eu), lg = rw2_unsigned_short_tag(in.path, 0x000fu),
                   lb = rw2_unsigned_short_tag(in.path, 0x0010u);
        if (lr && lg && lb) {
            out.panasonicLinearityLimits = {{*lr, *lg, *lb}};
            out.hasPanasonicLinearityLimits = true;
        }
        if (const auto bits = rw2_unsigned_short_tag(in.path, 0x000au)) {
            out.panasonicBitsPerSample = int(*bits);
            out.hasPanasonicBitsPerSample = true;
        }
    }

    // 每通道黑/白电平（ppp raw_decoder.cpp:5180-5269）。
    const bool skipMakerNote = in.dng || in.preDemosaiced;
    for (int i = 0; i < 4; ++i) {
        float black = float(in.black + (i < int(in.cblack.size()) ? in.cblack[i] : 0u));
        if (!skipMakerNote) {
            if (in.canonChannelBlack[i] > 0) black = float(in.canonChannelBlack[i]);
            if (black <= 0.f && in.canonAverageBlack > 0) black = float(in.canonAverageBlack);
        }
        r.black[i] = black;
        float white = in.linearMax[i] > 0 ? in.linearMax[i] : (in.maximum > 0 ? float(in.maximum) : 65535.f);
        if (!skipMakerNote && in.canonSpecularWhite > 0) white = float(in.canonSpecularWhite);
        r.white[i] = std::max(white, black + 1.f);
    }
    if (in.cblack.size() > 6) {
        const size_t rows = in.cblack[4], cols = in.cblack[5];
        if (rows > 0 && cols > 0 && rows * cols <= in.cblack.size() - 6) {
            r.blackRepeatRows = int(rows);
            r.blackRepeatCols = int(cols);
            for (size_t k = 0; k < rows * cols; ++k) r.blackRepeat.push_back(float(in.cblack[6 + k]));
        }
    }
    // maximum_sensor_black：无重复图样时取四通道最大，否则在 lcm 网格上取逐站点最大（cfa 取 2x2 的颜色索引近似为 0..3 全覆盖）。
    r.maximumBlack = *std::max_element(r.black.begin(), r.black.end());
    if (r.blackRepeatRows > 0) {
        float mx = 0.f;
        const int rr = std::lcm(2, r.blackRepeatRows), cc = std::lcm(2, r.blackRepeatCols);
        for (int y = 0; y < rr; ++y)
            for (int x = 0; x < cc; ++x)
                for (int c = 0; c < 4; ++c)
                    mx = std::max(mx, r.black[c] + r.blackRepeat[size_t(y % r.blackRepeatRows) * r.blackRepeatCols +
                                                                 size_t(x % r.blackRepeatCols)]);
        r.maximumBlack = mx;
    }

    std::optional<std::uint32_t> specular, normal;
    if (in.canonSpecularWhite > 0) specular = std::uint32_t(in.canonSpecularWhite);
    else if (in.linearMax[0] > 0) specular = std::uint32_t(in.linearMax[0]);
    if (in.canonNormalWhite > 0) normal = std::uint32_t(in.canonNormalWhite);

    if (cfg) {
        r.cameraKnown = true;
        r.canonicalCamera = cfg->canonicalCamera;
        if (const auto be = ResolveBaselineExposure(*cfg, in, out, formatFamily, mode, specular, normal)) {
            r.hasBaselineExposure = true;
            r.baselineExposureEv = *be;
        }
        if (const auto w = ResolveWhite(*cfg, in, out, formatFamily, mode, specular, normal); w && *w > 0) {
            r.hasLinearizationWhite = true;
            r.linearizationWhite = *w;
        }
    }
    {
        bool daylight = true;
        std::array<std::uint32_t, 4> wb{};
        for (int c = 0; c < 4; ++c) {
            if (in.wbDaylight[c] <= 0) daylight = false;
            wb[c] = in.wbDaylight[c] > 0 ? std::uint32_t(in.wbDaylight[c]) : 0u;
        }
        if (daylight) {
            const CanonCameraCalibrationReference* ref = find_canon_camera_calibration_reference(in.make, in.model);
            if (ref && ref->referenceIsShadeEntry)
                for (int c = 0; c < 4; ++c) wb[c] = in.wbShade[c] > 0 ? std::uint32_t(in.wbShade[c]) : 0u;
            if (const auto cal = derive_canon_camera_calibration(in.make, in.model, wb)) {
                r.hasCameraCalibration = cal->has_camera_calibration();
                r.cameraCalibration1 = cal->cameraCalibration1;
                r.cameraCalibration2 = cal->hasCameraCalibration2 ? cal->cameraCalibration2 : cal->cameraCalibration1;
                if (!cal->hasCameraCalibration1) r.cameraCalibration1 = r.cameraCalibration2;
            }
        }
    }
    // Stage2 白（ppp raw_linearization.cpp:75-100）。
    float W = r.hasLinearizationWhite ? float(r.linearizationWhite) : r.white[0];
    if (!(W > r.maximumBlack) && r.white[0] > r.maximumBlack) W = r.white[0];
    r.stage2White = W;
    // Sony YCbCr linear_max is the usable span, not an absolute sensor white.
    if (sonyRgb && in.linearMax[0] > 0 && std::isfinite(in.linearMax[0])) {
        r.stage2White = r.maximumBlack + in.linearMax[0];
    }
    return r;
}

} // namespace ppp_compat
