#pragma once

#include <array>

namespace pomraw {

// Post-setter DNG negative colour calibration. Matrix entries are already on
// dng_matrix::Round(10000)'s grid; AnalogBalance is identity when absent.
struct DngCameraCalibration {
    using Matrix = std::array<double, 9>;

    Matrix cameraCalibration1{{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0}};
    Matrix cameraCalibration2{{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0}};
    bool hasCameraCalibration1 = false;
    bool hasCameraCalibration2 = false;
    std::array<double, 3> analogBalance{{1.0, 1.0, 1.0}};

    bool has_camera_calibration() const
    {
        return hasCameraCalibration1 || hasCameraCalibration2;
    }
};

} // namespace pomraw
