// Standalone test: compile as C++17 with -Irtengine and link librtengine.a.
// No camera samples required. Synthetic little-endian TIFF with a SubIFD.
#include "ppp_compat/scene_linear_levels.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void writeTag(const std::filesystem::path& path, unsigned denominator)
{
    std::ofstream f(path, std::ios::binary);
    auto put = [&f](unsigned x, int bytes) {
        for (int i = 0; i < bytes; ++i) f.put(char((x >> (8 * i)) & 255));
    };
    f.write("II", 2);
    put(42, 2); put(8, 4);
    put(1, 2); put(330, 2); put(4, 2); put(1, 4); put(26, 4); put(0, 4);
    put(1, 2); put(0x7039, 2); put(5, 2); put(3, 4); put(44, 4); put(0, 4);
    put(3, 4); put(denominator, 4); put(2, 4); put(2, 4); put(3, 4); put(4, 4);
    check(bool(f), "write TIFF");
}
}

int main()
{
    using namespace ppp_compat;
    const auto path = std::filesystem::u8path(u8"电平-test.ARW");
    check(!std::filesystem::exists(path), "run in an empty scratch directory");
    LevelInputs in;
    in.path = path.u8string();
    in.make = "Sony";
    in.model = "unregistered";
    in.preDemosaiced = in.sonyYcbcr = true;
    in.black = 333;
    in.linearMax.fill(12000);
    in.asShotGain = {{6, 2, 3}};
    auto lv = ResolveSceneLinearLevels(in);
    check(lv.hasBakedWb && lv.bakedGain[0] == 3 && lv.bakedGain[2] == 1.5, "no tag");
    writeTag(path, 0);
    lv = ResolveSceneLinearLevels(in);
    check(lv.hasBakedWb && lv.bakedGain[0] == 3 && lv.bakedGain[2] == 1.5, "invalid ratio");
    writeTag(path, 2);
    lv = ResolveSceneLinearLevels(in);
    check(lv.hasBakedWb && lv.bakedGain[0] == 2 && lv.bakedGain[1] == 1 &&
          lv.bakedGain[2] == 2, "relative gain from SubIFD");
    check(lv.maximumBlack == 333 && lv.stage2White == 12333, "black-relative range");
    in.dng = true;
    check(!ResolveSceneLinearLevels(in).hasBakedWb, "linear DNG");
    in.dng = false;
    in.preDemosaiced = false;
    check(!ResolveSceneLinearLevels(in).hasBakedWb, "Bayer");
    in.preDemosaiced = true;
    in.sonyYcbcr = false;
    lv = ResolveSceneLinearLevels(in);
    check(!lv.hasBakedWb && lv.stage2White == 12000, "other RGB decoder");
    in.sonyYcbcr = true;
    in.asShotGain[1] = 0;
    check(!ResolveSceneLinearLevels(in).hasBakedWb, "invalid neutral");
    std::filesystem::remove(path);
    std::cout << "Sony YCbCr levels OK\n";
}
