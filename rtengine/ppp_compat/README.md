# ppp_compat

场景线性管线（`RTE_COLOR_PIPELINE_SCENE_LINEAR_DNG`）在 RAW 归一化这一步要和 ppp（pomraw）一致，涉及三项：
- 线性化白电平
- 黑电平
- BaselineExposure

这三项由机型规则决定，规则数据和解析逻辑都取自 ppp。

## 原样引入的文件

- `camera_compat.cpp`、`include/pomraw/{camera_compat,camera_calibration,float_compare}.h`：机型注册表查询与规则求值。
- `generated/`：ppp 相机注册表，共 1315 个机型。每个机型记录：
  - 默认 BaselineExposure
  - 白电平规则
  - BaselineExposure 规则
  - EXIF 型号别名

## 摘录自 ppp `src/raw_decoder.cpp` 的文件

函数体未改。

- `tiff_metadata_reader.h`：读取 RAW 私有 TIFF/MakerNote 标签，例如 Sony 0x7316/0x7000、Canon 高光色调优先、Nikon ISOInfo。
- `raw_decoder_rules.inc`：
  - 各品牌白电平解析，覆盖 Sony、Panasonic、Olympus、Samsung、Pentax、Leaf、Kodak
  - 机型别名
  - Fuji 0x9650 曝光偏移
  - Nikon 名义 ISO
  - 格式族与 builder mode 判定

## 本目录新写的文件

`scene_linear_levels.{h,cc}`：编排逻辑，对应 ppp `raw_decoder.cpp:4493-5065`、`5180-5269` 与 `raw_linearization.cpp`。

- **输入**：`RawImage::captureSceneLinearLevelInputs()` 在 LibRaw `unpack()` 之后采集。
- **使用方**：
  - `RawImageSource::getImage`：按 `(s - black) / (W - maxBlack)` 归一化，即 ppp 的 Stage2。
  - `rte_raw_session_get_color_context`：导出 `baseline_exposure_ev`。

## 来源与已知未覆盖项

来源：ppp 分支 `dev/3.19.1-add-raw`，commit `de268929b57e4b89dcacdc4c3afbcf287e7d6207`。同步 ppp 时整体替换上面原样引入和摘录的文件。

未覆盖：
- `ImageMaximumWithMinimum` 白电平规则：需要扫描整幅原始数据，这里没有实现，命中该规则时回退到通用解析。
- Canon sRAW/mRAW 的 bvar5 模式。
