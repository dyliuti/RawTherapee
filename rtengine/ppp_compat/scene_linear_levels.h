// 场景线性管线的 RAW 归一化：按 ppp(pomraw) 的机型规则求线性化白电平、黑电平与 BaselineExposure。
// 规则数据来自 ppp 的相机注册表（ppp_compat/generated，原样引入），解析逻辑同 ppp raw_decoder.cpp。
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ppp_compat {

// 取自 LibRaw（unpack 之后）与 RAW 文件本身的输入。
struct LevelInputs {
    std::string path;
    std::string make;            // LibRaw idata.normalized_make（为空时用 make）
    std::string model;           // LibRaw idata.normalized_model（为空时用 model）
    int iso = 0;                 // lround(other.iso_speed)
    int rawBitDepth = 0;         // color.raw_bps
    int rawWidth = 0;
    int rawHeight = 0;
    bool dng = false;
    bool preDemosaiced = false;  // sRAW/mRAW/linear DNG
    bool sonyYcbcr = false;     // decoder reports WB already applied
    std::array<double, 3> asShotGain{{0, 0, 0}};
    unsigned black = 0;
    std::vector<unsigned> cblack; // LibRaw color.cblack 全量
    std::array<float, 4> linearMax{{0, 0, 0, 0}};
    unsigned maximum = 0;
    std::array<int, 4> canonChannelBlack{{0, 0, 0, 0}};
    int canonAverageBlack = 0;
    int canonSpecularWhite = 0;
    int canonNormalWhite = 0;
    int canonHighlightTonePriority = 0;
    std::array<int, 2> olympusSensorCalibration{{0, 0}};
    std::array<int, 4> wbDaylight{{0, 0, 0, 0}}; // color.WB_Coeffs[LIBRAW_WBI_Daylight]
    std::array<int, 4> wbShade{{0, 0, 0, 0}};    // color.WB_Coeffs[LIBRAW_WBI_Shade]
};

struct SceneLinearLevels {
    // WB already in the decoded RGB, relative to green. Keep the original
    // as-shot neutral for DCP interpolation, the UI and neutral picking.
    bool hasBakedWb = false;
    std::array<double, 3> bakedGain{{1, 1, 1}};
    bool cameraKnown = false;
    std::string canonicalCamera;
    std::string formatFamily;
    std::string builderMode;
    std::array<float, 4> black{{0, 0, 0, 0}};      // LibRaw 颜色索引 0..3
    std::array<float, 4> white{{65535, 65535, 65535, 65535}};
    int blackRepeatRows = 0;
    int blackRepeatCols = 0;
    std::vector<float> blackRepeat;
    bool hasLinearizationWhite = false;
    std::uint32_t linearizationWhite = 0;
    float maximumBlack = 0.f;
    float stage2White = 65535.f; // Stage2 归一化分子：(s - b_site) / (stage2White - maximumBlack)
    bool hasBaselineExposure = false;
    float baselineExposureEv = 0.f;
    // DNG CameraCalibration1/2（Canon 由 MakerNote 日光 WB 推导，ppp raw_decoder.cpp:5160-5177）。
    bool hasCameraCalibration = false;
    std::array<double, 9> cameraCalibration1{{1, 0, 0, 0, 1, 0, 0, 0, 1}};
    std::array<double, 9> cameraCalibration2{{1, 0, 0, 0, 1, 0, 0, 0, 1}};
};

SceneLinearLevels ResolveSceneLinearLevels(const LevelInputs& in);

} // namespace ppp_compat
