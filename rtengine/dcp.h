/*
*  This file is part of RawTherapee.
*
*  Copyright (c) 2012 Oliver Duis <www.oliverduis.de>
*
*  RawTherapee is free software: you can redistribute it and/or modify
*  it under the terms of the GNU General Public License as published by
*  the Free Software Foundation, either version 3 of the License, or
*  (at your option) any later version.
*
*  RawTherapee is distributed in the hope that it will be useful,
*  but WITHOUT ANY WARRANTY; without even the implied warranty of
*  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
*  GNU General Public License for more details.
*
*  You should have received a copy of the GNU General Public License
*  along with RawTherapee.  If not, see <https://www.gnu.org/licenses/>.
*/

#pragma once

#include <map>
#include <vector>
#include <array>
#include <memory>

#include <glibmm/ustring.h>

#include "rtgui/threadutils.h"

#include "curves.h"
#include "noncopyable.h"

namespace rtengine
{

class ColorTemp;
class Imagefloat;
class DCPProfileApplyState;

class DCPProfile final
{
public:
    struct Illuminants {
        short light_source_1;
        short light_source_2;
        double temperature_1;
        double temperature_2;
        bool will_interpolate;
    };

    using Triple = std::array<double, 3>;
    using Matrix = std::array<Triple, 3>;
    // DNG CameraCalibration1/2（逐机个体校准，AnalogBalance 为单位阵）。场景线性管线按 ppp 由机型规则给出；
    // 生效时 ColorMatrix_i' = CC_i·CM_i，ForwardMatrix 路径按 dng_color_spec 用 inv(CC) 回到参考相机空间。
    struct CameraCalibration {
        Matrix cc1;
        Matrix cc2;
    };

    explicit DCPProfile(const Glib::ustring& filename);
    ~DCPProfile();

    explicit operator bool() const;

    bool getHasToneCurve() const;
    bool getHasLookTable() const;
    bool getHasHueSatMap() const;
    bool getHasBaselineExposureOffset() const;

    Illuminants getIlluminants() const;
    bool isValid() const;

    // White xy (CIE 1931) that renders a camera-space neutral (DNG
    // AsShotNeutral, max-normalized) neutral, using the profile color
    // matrices. preferred_illuminant: 0 auto, 1/2 force a matrix.
    std::array<double, 2> neutralToWhiteXy(const Triple& neutral, int preferred_illuminant,
                                           const CameraCalibration* cal = nullptr) const
    {
        return neutralToXy(neutral, preferred_illuminant, cal);
    }

    // Camera RGB -> linear working-space (e.g. ProPhoto) matrix for a given
    // CIE 1931 white xy, via the DNG forward model (same math as the render).
    // Returns false on a non-invertible/degenerate result. Row-major out[3][3].
    bool cameraToWorkingMatrix(const std::array<double, 2>& white_xy,
                               const Glib::ustring& working_space,
                               int preferred_illuminant, double out[9],
                               const CameraCalibration* cal = nullptr) const;

    // Camera-space neutral (max-normalized) for a given white: ColorMatrix(white)
    // * XYZ(white). Its reciprocal is the WB gain that balances that white.
    std::array<double, 3> cameraNeutralForWhite(const std::array<double, 2>& white_xy,
                                                int preferred_illuminant,
                                                const CameraCalibration* cal = nullptr) const;

    // 场景线性管线导出给调用方的 profile 数据（DNG 语义，未做任何拟合/修正）。
    struct HsvTableExport {
        int hue_divisions = 0, sat_divisions = 0, val_divisions = 0; // 0 = 无表
        bool srgb_value_encoding = false;
        std::vector<float> data; // DNG 原始顺序，每项 {hue shift(度), sat scale, val scale}
    };
    struct ColorContextExport {
        double illuminant_mix = 1.0;   // HueSatMap1 的权重（按白点 1/T 插值，DNG）
        HsvTableExport hue_sat_map;    // 已按白点混合
        HsvTableExport look_table;
        int tone_curve_source = 0;     // 0 无，1 DCP ProfileToneCurve，2 Adobe 默认曲线
        std::vector<float> tone_curve_xy;
        bool has_baseline_exposure_offset = false;
        double baseline_exposure_offset = 0.0;
        int default_black_render = -1; // -1 未给出，0 Auto，1 None
    };
    bool exportColorContext(const std::array<double, 2>& white_xy, ColorContextExport& out) const;

    void apply(
        Imagefloat* img,
        int preferred_illuminant,
        const Glib::ustring& working_space,
        const ColorTemp& white_balance,
        const Triple& pre_mul,
        const Matrix& cam_wb_matrix,
        bool apply_hue_sat_map = true
    ) const;
    void setStep2ApplyState(const Glib::ustring& working_space, bool use_tone_curve, bool apply_look_table, bool apply_baseline_exposure, DCPProfileApplyState& as_out);
    void step2ApplyTile(float* r, float* g, float* b, int width, int height, int tile_width, const DCPProfileApplyState& as_in) const;

private:
    struct HsbModify {
        float hue_shift;
        float sat_scale;
        float val_scale;
    };

    struct HsdTableInfo {
        int hue_divisions;
        int sat_divisions;
        int val_divisions;
        int hue_step;
        int val_step;
        unsigned int array_count;
        bool srgb_gamma;
        struct {
            float h_scale;
            float s_scale;
            float v_scale;
            int max_hue_index0;
            int max_sat_index0;
            int max_val_index0;
            int hue_step;
            int val_step;
        } pc;
    };

    Matrix findXyztoCamera(const std::array<double, 2>& white_xy, int preferred_illuminant,
                           const CameraCalibration* cal = nullptr) const;
    std::array<double, 2> neutralToXy(const Triple& neutral, int preferred_illuminant,
                                      const CameraCalibration* cal = nullptr) const;
    Matrix makeXyzCam(const ColorTemp& white_balance, const Triple& pre_mul, const Matrix& cam_wb_matrix, int preferred_illuminant) const;
    // The white_xy -> camera->XYZ(D50) half of makeXyzCam, shared with
    // cameraToWorkingMatrix so the WB queries match the render exactly.
    Matrix xyzCamForWhiteXy(const std::array<double, 2>& white_xy, int preferred_illuminant,
                            const CameraCalibration* cal = nullptr) const;
    std::vector<HsbModify> makeHueSatMap(const ColorTemp& white_balance, int preferred_illuminant) const;
    void hsdApply(const HsdTableInfo& table_info, const std::vector<HsbModify>& table_base, float& h, float& s, float& v) const;

    Matrix color_matrix_1;
    Matrix color_matrix_2;
    bool has_color_matrix_1;
    bool has_color_matrix_2;
    bool has_forward_matrix_1;
    bool has_forward_matrix_2;
    bool has_tone_curve;
    bool has_baseline_exposure_offset;
    bool will_interpolate;
    bool valid;
    Matrix forward_matrix_1;
    Matrix forward_matrix_2;
    double temperature_1;
    double temperature_2;
    double baseline_exposure_offset;
    std::vector<HsbModify> deltas_1;
    std::vector<HsbModify> deltas_2;
    std::vector<HsbModify> look_table;
    HsdTableInfo delta_info;
    HsdTableInfo look_info;
    short light_source_1;
    short light_source_2;

    AdobeToneCurve tone_curve;
    int tone_curve_source = 0;
    std::vector<float> tone_curve_xy;
    int default_black_render = -1;
};

class DCPProfileApplyState final
{
public:
    DCPProfileApplyState();
    ~DCPProfileApplyState();

private:
    struct Data;

    const std::unique_ptr<Data> data;

    friend class DCPProfile;
};

class DCPStore final :
    public NonCopyable
{
public:
    ~DCPStore();
    static DCPStore* getInstance();

    void init(const Glib::ustring& rt_profile_dir, bool loadAll = true);

    static bool isValidDCPFileName(const Glib::ustring& filename);

    DCPProfile* getProfile(const Glib::ustring& filename) const;
    DCPProfile* getStdProfile(const Glib::ustring& camShortName) const;

private:
    DCPStore() = default;

    mutable MyMutex mutex;
    std::vector<Glib::ustring> profileDir;

    // these contain standard profiles from RT. keys are all in uppercase, file path is value
    std::map<std::string, Glib::ustring> file_std_profiles;

    // Maps file name to profile as cache
    mutable std::map<std::string, DCPProfile*> profile_cache;
};

}
