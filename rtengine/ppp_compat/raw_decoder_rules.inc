// ppp(pomraw) RAW 电平/曝光规则的输入解析函数，原样摘自 pomraw/src/raw_decoder.cpp（commit 见 README.md）。
// 由 scene_linear_levels.cc 包含；RawNegative 为本模块的最小字段子集（字段名与 ppp 一致）。
// The in-mask model ids, decoded from the two calibration masks; decoding
// both masks reproduces this set exactly.
static const std::unordered_set<int> kSonyPostDecoderWhiteIds{
    0x2AC, 0x2AD, 0x2AF, 0x2B0, 0x2B2, 0x2B3, 0x2B5, 0x2B6, 0x2B7, 0x2BA, 0x2BB,
    0x2BE, 0x2BF, 0x2C0, 0x2C1, 0x2C2, 0x2C3, 0x2C6, 0x2C7, 0x2C8, 0x2C9, 0x2CA,
    0x2CB, 0x2CD, 0x2CE, 0x2CF, 0x2D0, 0x2D1, 0x2ED, 0x2F1, 0x2FE, 0x2FF, 0x300,
};

// The out-of-mask scalar: w25 as the file-type cascade leaves it for types 0
// and 2. The four sets are disjoint, so the test order below does not matter.
// Each is the decoding of one bitmask test in the cascade.
static std::uint32_t sony_arw_model_scalar(int modelId)
{
    static const std::unordered_set<int> k3FF2{
        0x2C6, 0x2C7, 0x2CE, 0x2CF, 0x2FE};
    static const std::unordered_set<int> k3FF4{
        0x2B3, 0x2B6, 0x2B7, 0x2BA, 0x2C2, 0x2CD, 0x2D0, 0x2D1, 0x2ED, 0x300};
    // Includes the three fallthrough ranges that preset the same value.
    static const std::unordered_set<int> k3FFF{
        0x293, 0x294, 0x295, 0x296, 0x297, 0x298, 0x299, 0x29A, 0x29F,
        0x2A0, 0x2A1, 0x2BB, 0x2C3, 0x2C8, 0x2C9, 0x2CA, 0x2CB, 0x2F1};
    if (k3FF2.count(modelId)) return 0x3FF2u;
    if (k3FF4.count(modelId)) return 0x3FF4u;
    if (k3FFF.count(modelId)) return 0x3FFFu;
    return 0x3FACu; // the cascade's own default
}

// Sub-size (RAW-M / RAW-S) raw width presets, from the builder's per-model
// switch. Only these in-mask ids preset sub-size widths; for every other id
// the width match cannot succeed and size_subtype stays 0.
struct SonySubSizeSlot {
    int modelId;
    int mediumWidth;
    int smallWidth;
};
static const SonySubSizeSlot kSonySubSizeSlots[] = {
    {0x2B6, 5120, 3584}, {0x2B7, 6656, 5120}, {0x2BA, 5120, 3584},
    {0x2C2, 6656, 5120}, {0x2C7, 5632, 4608}, {0x2C8, 5632, 4608},
    {0x2CB, 4096, 3072}, {0x2CD, 5120, 3584}, {0x2D1, 6656, 5120},
    {0x2ED, 7168, 5120},
};

std::optional<std::uint32_t> resolve_sony_arw_linearization_white(
    const CameraConfig& config,
    const RawNegative& raw)
{
    if (!raw.hasSonyRawFileType) return std::nullopt;
    const int fileType = raw.sonyRawFileType;

    // The builder reads the internal model id from metadata+. This engine
    // has no equivalent field, but the generated registry records the same id
    // per camera inside the white evidence string, which is the extractor's
    // transcription of the builder's own dispatch. Parse it back out rather
    // than maintaining a second camera-name table that could drift from it.
    int modelId = -1;
    {
        const std::string& ev = config.linearizationWhiteEvidence;
        const auto pos = ev.find("model_id=0x");
        if (pos != std::string::npos) {
            try {
                modelId = static_cast<int>(
                    std::stoul(ev.substr(pos + 11, 3), nullptr, 16));
            } catch (...) {
            }
        }
    }
    if (modelId < 0) return std::nullopt;

    // The mask test comes first, before any file-type scalar. All
    // file-type arms converge and fall into it, so the scalar default is
    // dead on the in-mask side: an in-mask id with file type 4 runs the
    // tree below.
    if (kSonyPostDecoderWhiteIds.count(modelId) > 0) {
        // The proved in-mask tree, in the builder's own order. See the header
        // comment for the tag-level identity of each input.
        int sizeSubtype = 0;
        if (raw.sonyRawIfdSamplesPerPixel == 3 &&
            raw.sonyRawIfdBitsPerSample == 15) {
            for (const SonySubSizeSlot& slot : kSonySubSizeSlots) {
                if (slot.modelId != modelId) continue;
                if (raw.rawWidth == slot.mediumWidth) {
                    sizeSubtype = 1;
                } else if (raw.rawWidth == slot.smallWidth) {
                    sizeSubtype = 2;
                }
                break;
            }
        }

        std::optional<std::uint32_t> white;
        const bool subSizeArm = raw.sonyMakerBlack0 != 0
            ? sizeSubtype != 0
            : (sizeSubtype & 1) != 0;
        if (subSizeArm) {
            // Fail closed if ReferenceBlackWhite is missing: the builder
            // would read an uninitialized field, which no valid sub-size
            // frame produces.
            if (!raw.hasSonyReferenceWhite) return std::nullopt;
            white = static_cast<std::uint32_t>(
                std::lround(raw.sonyReferenceWhite));
        } else if (raw.sonyRawIfdSamplesPerPixel == 3 &&
                   raw.sonyRawIfdPhotometric == 34892) {
            white = std::uint32_t{16383u};
        } else if (fileType == 6) {
            white = std::uint32_t{32800u};
        } else if (raw.hasSonyDngWhiteLevel) {
            white = raw.sonyDngWhiteLevel;
        } else if (raw.sonyRawIfdBitsPerSample > 0 &&
                   raw.sonyRawIfdBitsPerSample < 32) {
            // The parser's absent-tag fixup: 2^BitsPerSample - 1.
            white = (1u << static_cast<unsigned>(
                         raw.sonyRawIfdBitsPerSample)) -
                1u;
        } else if (raw.rawBitDepth > 0 && raw.rawBitDepth < 32) {
            white = (1u << static_cast<unsigned>(raw.rawBitDepth)) - 1u;
        } else {
            return std::nullopt;
        }

        // ILCE-7RM4 / ILCE-7RM4A at base ISO 80 or 160 override the tree.
        if ((modelId & ~1) == 0x2C0 && (raw.iso == 80 || raw.iso == 160)) {
            white = std::uint32_t{15000u};
        }
        return white;
    }

    // Out-of-mask: the setter stores w25 as the cascade left it.
    // Every file type other than 0 and 2 leaves there -- including 6,
    // whose arm is unreachable from here.
    if (fileType == 0 || fileType == 2) return sony_arw_model_scalar(modelId);
    return std::uint32_t{4095u};
}

// Samsung SRW white ladder. The builder compares the EXIF ISO shifted right
// by the smart-range flag against a threshold; the flag's producers are the
// MakerNote SmartRange word (NX20 generation) or the NX10/NX11 firmware
// block byte -- see TiffMetadataReader::samsung_smart_range. The registry
// records the arm's expression; evaluate it from those public inputs.
std::optional<std::uint32_t> resolve_samsung_linearization_white(
    const CameraConfig& config,
    int iso,
    bool smartRange)
{
    unsigned threshold = 0;
    unsigned low = 0;
    unsigned high = 0;
    if (std::sscanf(
            config.linearizationWhiteExpression.c_str(),
            "(iso >> bool(metadata_uint32_0x1610)) <= %u ? %u : %u",
            &threshold, &low, &high) != 3) {
        return std::nullopt;
    }
    const int effectiveIso = smartRange ? (iso >> 1) : iso;
    return effectiveIso <= static_cast<int>(threshold) ? low : high;
}

// Olympus ORF sensor-calibration white. The metadata word is the first value
// of the RawInfo MakerNote sub-IFD tag 0x805 pair, which the bundled decoder
// already surfaces as SensorCalibration[0]. A missing tag leaves the field
// zero-initialized, which the expression resolves to its floor constant.
std::optional<std::uint32_t> resolve_olympus_linearization_white(
    const CameraConfig& config,
    std::uint32_t sensorCalibration0)
{
    unsigned floorA = 0;
    unsigned floorB = 0;
    unsigned numerator = 0;
    unsigned denominator = 0;
    if (std::sscanf(
            config.linearizationWhiteExpression.c_str(),
            "metadata_uint32_0x2150 <= %u ? %u : "
            "floor((%u/%u) * metadata_uint32_0x2150 + 0.5)",
            &floorA, &floorB, &numerator, &denominator) != 4 ||
        floorA != floorB || denominator == 0) {
        return std::nullopt;
    }
    if (sensorCalibration0 <= floorA) return floorA;
    const double scaled = static_cast<double>(numerator) /
            static_cast<double>(denominator) *
            static_cast<double>(sensorCalibration0) +
        0.5;
    return static_cast<std::uint32_t>(scaled);
}

// Leaf MOS white. Every Leaf arm is guarded by the metadata byte that the
// keyed-block parser sets when it decodes the TIFF tag 0x8606 payload, so
// the guard is simply that tag's presence. The arm bodies are either a
// constant or a plane-maximum clamp.
std::optional<std::uint32_t> resolve_leaf_linearization_white(
    const CameraConfig& config,
    bool pktsBlockPresent,
    std::optional<std::uint32_t> planeMaximum)
{
    if (!pktsBlockPresent) return std::nullopt;
    const std::string& expression = config.linearizationWhiteExpression;
    unsigned cap = 0;
    unsigned minimum = 0;
    if (std::sscanf(
            expression.c_str(),
            "max(min(unsigned_plane_max(builder_image),%u),%u)",
            &cap, &minimum) == 2) {
        if (!planeMaximum.has_value()) return std::nullopt;
        return std::max(std::min(*planeMaximum, cap), minimum);
    }
    if (!expression.empty() &&
        expression.find_first_not_of("0123456789") == std::string::npos) {
        return static_cast<std::uint32_t>(std::stoul(expression));
    }
    return std::nullopt;
}

// Pentax PEF white. The blocked metadata word has a single producer in the
// maker-note tag dispatcher: tag 0x7E (WhiteLevel), read as uint32. The
// bundled decoder stores that same tag into all four linear_max entries, so
// the arm's expression is evaluated from it; zero (tag absent) selects the
// arm's fallback constant.
std::optional<std::uint32_t> resolve_pentax_linearization_white(
    const CameraConfig& config,
    std::uint32_t makerWhiteLevel)
{
    const std::string& expression = config.linearizationWhiteExpression;
    unsigned cap = 0;
    unsigned fallback = 0;
    if (std::sscanf(
            expression.c_str(),
            "metadata_uint32_0x1e14 ? min(metadata_uint32_0x1e14,%u) : %u",
            &cap, &fallback) == 2) {
        return makerWhiteLevel != 0
            ? std::min(makerWhiteLevel, static_cast<std::uint32_t>(cap))
            : fallback;
    }
    if (std::sscanf(
            expression.c_str(),
            "metadata_uint32_0x1e14 ? metadata_uint32_0x1e14 : %u",
            &fallback) == 1) {
        return makerWhiteLevel != 0 ? makerWhiteLevel : fallback;
    }
    return std::nullopt;
}

// Kodak KDC constant white. The arm's only private guard is the byte set at
// the entry of the parser for Kodak's native metadata block (block id
// 0xFE00), which is the KDC container's own header block, so the guard is
// satisfied by construction for any decodable KDC file.
std::optional<std::uint32_t> resolve_kodak_secondary_linearization_white(
    const CameraConfig& config)
{
    const std::string& expression = config.linearizationWhiteExpression;
    if (!expression.empty() &&
        expression.find_first_not_of("0123456789") == std::string::npos) {
        return static_cast<std::uint32_t>(std::stoul(expression));
    }
    return std::nullopt;
}

// Whites proved during calibration but absent from the generated
// registry because their records carry a partial status the generator does
// not emit expressions for. The D2000/D6000 arms are the constant 4095 in
// both of their builder entries; the 10D/300D CRW arm selects 32768 only
// when the engine's own generated linearization table is installed, so the
// untabled 4000 arm is the one matching this pipeline's raw domain. Alias
// resolution runs first, so the Kodak DCS520C/DCS560C twins inherit these.
struct ProvedConstantWhite {
    const char* camera;
    std::uint32_t white;
    const char* evidence;
};
static const ProvedConstantWhite kProvedConstantWhites[] = {
    {"Canon EOS D2000", 4095u,
     "calibrated"},
    {"Canon EOS D6000", 4095u,
     "calibrated"},
    {"Canon EOS 10D", 4000u,
     "calibrated"},
    {"Canon EOS 300D", 4000u,
     "calibrated"},
    // The Nikon builder's white dispatch presets 0xfff before its per-model
    // byte table and only consults the table for ids 0x139..0x191; these
    // Coolpix ids fall outside that window on both sides, so they take the
    // preset straight to the final setter. The decode was cross-checked
    // against the D50 group, whose ids land on the same setter branch the
    // registry already attributes to it.
    {"Nikon Coolpix 5000", 4095u,
     "calibrated"},
    {"Nikon Coolpix 5400", 4095u,
     "calibrated"},
    {"Nikon Coolpix 5700", 4095u,
     "calibrated"},
    {"Nikon Coolpix 8400", 4095u,
     "calibrated"},
    {"Nikon Coolpix 8700", 4095u,
     "calibrated"},
    {"Nikon Coolpix 8800", 4095u,
     "calibrated"},
    {"Nikon Coolpix P950", 4095u,
     "calibrated"},
    {"Nikon Coolpix P1000", 4095u,
     "calibrated"},
    {"Nikon Coolpix P1100", 4095u,
     "calibrated"},
    {"Nikon Coolpix A1000", 4095u,
     "calibrated"},
};

// Rebadged bodies share their twin's internal model id: the model-name
// dispatch arm materializes both names and selects by an EXIF-model substring
// compare, so the builder-derived rules (linearization white, and the rest of
// the id-keyed pipeline) are the twin's. The registry keeps separate records
// per name -- the alias side is typically "unverified" -- so white resolution
// consults the twin's record through this table. Color (DCP) stays with the
// camera's own record; only builder-derived resolution goes through the twin.
struct CameraBuilderAlias {
    const char* alias;
    const char* primary;
    const char* evidence;
};
static const CameraBuilderAlias kCameraBuilderAliases[] = {
    {"Leica Digilux 2", "Panasonic DMC-LC1",
     "calibrated"},
    {"Leica D-LUX 3", "Panasonic DMC-LX2",
     "calibrated"},
    {"Leica D-LUX 4", "Panasonic DMC-LX3",
     "calibrated"},
    {"Leica D-LUX 5", "Panasonic DMC-LX5",
     "calibrated"},
    {"Leica D-LUX 6", "Panasonic DMC-LX7",
     "calibrated"},
    {"Leica D-LUX (Typ 109)", "Panasonic DMC-LX100",
     "calibrated"},
    {"Leica D-Lux 7", "Panasonic DC-LX100M2",
     "calibrated"},
    {"Leica C (Typ 112)", "Panasonic DMC-LF1",
     "calibrated"},
    {"Leica V-LUX 1", "Panasonic DMC-FZ50",
     "calibrated"},
    {"Leica V-LUX (Typ 114)", "Panasonic DMC-FZ1000",
     "calibrated"},
    // C-Lux resolves through dynamic-name canonicalization; its calibration
    // identity is the DC-ZS200 record.
    {"Leica C-Lux", "Panasonic DC-ZS200",
     "calibrated"},
    {"Nikon D70s", "Nikon D50",
     "calibrated"},
    // The name arm selects among D70 (id 0x153), D70s (0x154) and the
    // default D50; all three ids appear together in the D50 record's white
    // rule, so the builder-side behavior is one and the same.
    {"Nikon D70", "Nikon D50",
     "calibrated"},
    // DMC-L1 and Leica DIGILUX 3 share internal id 0x1e8; the arm picks the
    // Leica name when the EXIF model contains DIGILUX3, else the Panasonic
    // name. The Leica record carries the shape C white expression.
    {"Panasonic DMC-L1", "Leica DIGILUX 3",
     "calibrated"},
    // The name dispatch reaches the ILCE-7 arm from id 0x2b4 and the
    // ILCE-7M2 tail from 0x2b8. The extractor attributed 0x2b4 to the M2
    // record, but both ids are out-of-mask and both resolve through the
    // same scalar default, so the M2 record evaluates correctly for the
    // ILCE-7 as well.
    {"Sony ILCE-7", "Sony ILCE-7M2",
     "calibrated"},
    // Aptus-II 10 / Mamiya DM56 product arm rewrites to model id 0xfe; the
    // leaf builder's white select masks the id with ~0xf and compares
    // against 0xf0, so 0xfe lands on the constant-15000 side with the
    // 10R/5/6/7/8 records.
    {"Leaf Aptus-II 10", "Leaf Aptus-II 10R",
     "calibrated"},
    {"Sony DSC-HX95", "Sony DSC-HX99",
     "calibrated"},
    {"Panasonic DMC-G2", "Panasonic DMC-G10",
     "calibrated"},
    {"PENTAX K2000", "PENTAX K-m",
     "calibrated"},
    {"Fujifilm FinePix E550", "Fujifilm FinePix F810",
     "calibrated"},
    {"Kodak DCS Pro SLR/n", "Kodak DCS Pro SLR/c",
     "calibrated"},
    {"Kodak DCS520C", "Canon EOS D2000",
     "calibrated"},
    {"Kodak DCS560C", "Canon EOS D6000",
     "calibrated"},
    {"Kodak DCS460", "Kodak EOSDCS1",
     "calibrated"},
    {"Panasonic DMC-LX1", "Leica D-Lux2",
     "calibrated"},
    {"Mamiya M31", "Phase One P30+",
     "calibrated"},
    {"Mamiya M18", "Phase One P21+",
     "calibrated"},
    {"Mamiya M22", "Phase One P25+",
     "calibrated"},
};

const CameraBuilderAlias* find_camera_builder_alias(const std::string& camera)
{
    for (const CameraBuilderAlias& alias : kCameraBuilderAliases) {
        if (camera == alias.alias) return &alias;
    }
    return nullptr;
}


std::optional<std::uint32_t> resolve_panasonic_neutrals_arm(
    std::string expression,
    int iso)
{
    while (!expression.empty()) {
        while (!expression.empty() && expression.front() == '(') {
            expression.erase(expression.begin());
        }
        if (expression.rfind("4095 if metadata_channel_count_0xcf0", 0) == 0) {
            return std::uint32_t{4095u};
        }
        std::size_t pos = 0;
        while (pos < expression.size() && expression[pos] >= '0' &&
               expression[pos] <= '9') {
            ++pos;
        }
        if (pos == 0) return std::nullopt;
        std::uint32_t value = 0;
        try {
            value = static_cast<std::uint32_t>(
                std::stoul(expression.substr(0, pos)));
        } catch (...) {
            return std::nullopt;
        }
        const std::string ifIso = " if ISO ";
        if (expression.compare(pos, ifIso.size(), ifIso) != 0) {
            return std::nullopt;
        }
        std::size_t opPos = pos + ifIso.size();
        std::string op;
        if (expression.compare(opPos, 2, "==") == 0) {
            op = "==";
        } else if (expression.compare(opPos, 2, "<=") == 0) {
            op = "<=";
        } else if (expression.compare(opPos, 1, "<") == 0) {
            op = "<";
        } else {
            return std::nullopt;
        }
        std::size_t numPos = opPos + op.size();
        while (numPos < expression.size() && expression[numPos] == ' ') {
            ++numPos;
        }
        std::size_t numEnd = numPos;
        while (numEnd < expression.size() && expression[numEnd] >= '0' &&
               expression[numEnd] <= '9') {
            ++numEnd;
        }
        if (numEnd == numPos) return std::nullopt;
        int threshold = 0;
        try {
            threshold = std::stoi(expression.substr(numPos, numEnd - numPos));
        } catch (...) {
            return std::nullopt;
        }
        if (iso <= 0) return std::nullopt;
        const bool taken = op == "==" ? iso == threshold
            : op == "<="              ? iso <= threshold
                                      : iso < threshold;
        if (taken) return value;
        const std::string elseToken = " else ";
        if (expression.compare(numEnd, elseToken.size(), elseToken) != 0) {
            return std::nullopt;
        }
        expression.erase(0, numEnd + elseToken.size());
    }
    return std::nullopt;
}

struct PanasonicWhiteExpression {
    bool recognized = false;
    // true for shape A (three limits reduced in-arm), false for shape B
    // (+, i.e. the same reduction already capped ).
    bool readsLimitsDirectly = false;
    std::uint32_t cap = 0;
    // Non-zero when the arm selects the cap on raw bit depth == 12.
    std::uint32_t twelveBitCap = 0;
};

PanasonicWhiteExpression parse_panasonic_white_expression(
    const std::string& expression)
{
    PanasonicWhiteExpression parsed;
    const bool direct =
        expression.find("metadata_uint32_0x1ca4") != std::string::npos;
    const bool viaPrecomputed =
        expression.find("metadata_uint32_0x1cb0") != std::string::npos;
    if (!direct && !viaPrecomputed) return parsed;
    if (expression.rfind("min(", 0) != 0) return parsed;
    // The cap is the expression's last comma-separated operand, either a plain
    // integer or `4095 if raw_bit_depth == 12 else N`.
    const auto lastComma = expression.rfind(',');
    if (lastComma == std::string::npos) return parsed;
    std::string cap = expression.substr(lastComma + 1);
    while (!cap.empty() && cap.back() == ')') {
        cap.pop_back();
    }
    const auto conditional = cap.find(" if raw_bit_depth == 12 else ");
    try {
        if (conditional != std::string::npos) {
            parsed.twelveBitCap = static_cast<std::uint32_t>(
                std::stoul(cap.substr(0, conditional)));
            parsed.cap = static_cast<std::uint32_t>(
                std::stoul(cap.substr(conditional + 29)));
        } else {
            parsed.cap = static_cast<std::uint32_t>(std::stoul(cap));
        }
    } catch (...) {
        return parsed;
    }
    if (parsed.cap == 0) return parsed;
    parsed.readsLimitsDirectly = direct;
    parsed.recognized = true;
    return parsed;
}

std::optional<std::uint32_t> resolve_panasonic_linearization_white(
    const CameraConfig& config,
    const RawNegative& raw)
{
    // Shape C runs first: its models may not carry the linearity-limit tags
    // at all, so it must not be gated on them.
    if (config.linearizationWhiteExpression.find(
            "metadata_channel_count_0xcf0") != std::string::npos) {
        return resolve_panasonic_neutrals_arm(
            config.linearizationWhiteExpression, raw.iso);
    }

    if (!raw.hasPanasonicLinearityLimits) return std::nullopt;
    const PanasonicWhiteExpression arm =
        parse_panasonic_white_expression(config.linearizationWhiteExpression);
    if (!arm.recognized) return std::nullopt;

    std::uint32_t cap = arm.cap;
    if (arm.twelveBitCap != 0) {
        // The arms // read +, whose only
        // producer is tag 0x0a. Fail closed when the tag is absent rather than
        // guessing which side of the `cmp w8,#0xc` the frame falls on.
        if (!raw.hasPanasonicBitsPerSample) return std::nullopt;
        cap = raw.panasonicBitsPerSample == 12 ? arm.twelveBitCap : arm.cap;
    }

    std::uint32_t white = std::min(
        {raw.panasonicLinearityLimits[0], raw.panasonicLinearityLimits[1],
         raw.panasonicLinearityLimits[2]});
    if (!arm.readsLimitsDirectly) {
        // Shape B reads the field the parser already capped.
        white = std::min<std::uint32_t>(white, 0x3fffu);
    }
    return std::min(white, cap);
}

std::optional<std::uint32_t> unsigned_plane_maximum(
    const std::uint16_t* image,
    int pitchSamples,
    int rawWidth,
    int rawHeight,
    const Rect& area,
    int bottomTrim)
{
    if (image == nullptr || pitchSamples < rawWidth || rawWidth <= 0 ||
        rawHeight <= 0 || area.x < 0 || area.y < 0 || area.width <= 0 ||
        area.height <= bottomTrim || bottomTrim < 0 ||
        area.x + area.width > rawWidth || area.y + area.height > rawHeight) {
        return std::nullopt;
    }
    const int scanHeight = area.height - bottomTrim;
    std::uint32_t maximum = 0u;
    for (int y = 0; y < scanHeight; ++y) {
        const std::uint16_t* row =
            image + static_cast<std::size_t>(area.y + y) * pitchSamples +
            area.x;
        for (int x = 0; x < area.width; ++x) {
            maximum = std::max(maximum, static_cast<std::uint32_t>(row[x]));
        }
    }
    return maximum;
}

std::optional<int> canon_highlight_tone_priority_byte(const std::string& path)
{
    TiffMetadataReader reader(path);
    if (const auto lighting =
            reader.canon_lighting_opt_highlight_tone_priority()) {
        return *lighting != 0u ? 1 : 0;
    }
    if (const auto custom = reader.canon_custom_function_value(0x0203u)) {
        return *custom == 1u ? 1 : 0;
    }
    return std::nullopt;
}

std::optional<FujiRawExposureBias> read_fuji_raw_exposure_bias(
    const std::string& path)
{
    // RAF container: the big-endian offset at header byte 92 points at the
    // metadata directory LibRaw walks in parse_fuji. Its layout is a 4-byte
    // entry count followed by (u16 tag, u16 byte count, payload) triples laid
    // end to end -- no TIFF value-offset indirection -- and every field is
    // big-endian, because LibRaw reaches this directory with `order` still
    // holding the RAF magic's first two bytes ("FU"), which its get2/get4 treat
    // as big-endian.
    //
    // Tags 0x9650 and 0x9651 both hold the raw exposure bias as
    // (s16 numerator, s16 denominator). The reference renderer reads only
    // 0x9650, the tag LibRaw surfaces as makernotes.fuji.ExpoMidPointShift:
    // the sole immediate compare against a 0x965x tag in its whole text
    // section is at 0x00abf898 against 0x9650, whose handler demands a byte
    // count of exactly 4 (0x00abfa7c), reads two u16 and sign-extends both
    // (0x00abfad8/0x00abfae4), requires the denominator to be at least 1
    // (0x00abfadc) and stores numerator then denominator into the metadata
    // object. Nothing reads 0x9651, so the three corpus frames where the two
    // disagree by 0.23 EV (GFX50S-II DSCF1226/DSCF4609, GFX100S DSCF3923) take
    // the 0x9650 value; an earlier reading preferred 0x9651 because the
    // consumer was wrong, not because the tag was.
    std::ifstream input(path, std::ios::binary);
    std::array<unsigned char, 96> header{};
    if (!input.read(reinterpret_cast<char*>(header.data()), header.size())) {
        return std::nullopt;
    }
    static const char kMagic[] = "FUJIFILMCCD-RAW ";
    if (std::memcmp(header.data(), kMagic, 16) != 0) return std::nullopt;
    auto be32 = [](const unsigned char* at) {
        return (static_cast<std::uint32_t>(at[0]) << 24) |
               (static_cast<std::uint32_t>(at[1]) << 16) |
               (static_cast<std::uint32_t>(at[2]) << 8) |
               static_cast<std::uint32_t>(at[3]);
    };
    const std::uint32_t metadataOffset = be32(header.data() + 92);
    if (metadataOffset == 0u) return std::nullopt;
    input.seekg(metadataOffset);
    std::array<unsigned char, 4> countBytes{};
    if (!input.read(
            reinterpret_cast<char*>(countBytes.data()), countBytes.size())) {
        return std::nullopt;
    }
    const std::uint32_t entryCount = be32(countBytes.data());
    // LibRaw's own sanity bound on this directory.
    if (entryCount == 0u || entryCount > 255u) return std::nullopt;
    std::optional<FujiRawExposureBias> result;
    for (std::uint32_t entry = 0; entry < entryCount; ++entry) {
        std::array<unsigned char, 4> head{};
        if (!input.read(reinterpret_cast<char*>(head.data()), head.size())) {
            break;
        }
        const std::uint32_t tag =
            (static_cast<std::uint32_t>(head[0]) << 8) |
            static_cast<std::uint32_t>(head[1]);
        const std::uint32_t byteCount =
            (static_cast<std::uint32_t>(head[2]) << 8) |
            static_cast<std::uint32_t>(head[3]);
        if (tag == 0x9650u && byteCount == 4u) {
            std::array<unsigned char, 4> payload{};
            if (!input.read(
                    reinterpret_cast<char*>(payload.data()), payload.size())) {
                break;
            }
            const auto numerator = static_cast<std::int16_t>(
                (static_cast<std::uint16_t>(payload[0]) << 8) |
                static_cast<std::uint16_t>(payload[1]));
            const auto denominator = static_cast<std::int16_t>(
                (static_cast<std::uint16_t>(payload[2]) << 8) |
                static_cast<std::uint16_t>(payload[3]));
            if (denominator < 1) continue;
            result = FujiRawExposureBias{
                static_cast<double>(numerator) /
                    static_cast<double>(denominator),
                static_cast<std::uint16_t>(tag)};
            continue;
        }
        input.seekg(byteCount, std::ios::cur);
        if (!input) break;
    }
    return result;
}

float fuji_baseline_exposure_from_adapter(
    float adapterEv, double expoMidPointShift)
{
    // 0x00d3dbcc forms the delta in doubles (`fmov d1,#-0.5; fsub d8,d1,d0`),
    // 0x00d3dc18 adds it to the value read back from +0x138, and 0x00d3dc24
    // stores the sum with denominator 100, so the result lands on hundredths.
    const double adjusted =
        static_cast<double>(adapterEv) - 0.5 - expoMidPointShift;
    return static_cast<float>(std::round(adjusted * 100.0) / 100.0);
}

std::optional<int> read_nikon_nominal_iso(const std::string& path)
{
    TiffMetadataReader reader(path);
    // Exif ISOSpeedRatings wins wherever the body writes it; the MakerNote
    // producer is reached only while the field is still zero.
    if (reader.exif_iso_speed_ratings_present()) return std::nullopt;
    const auto code = reader.nikon_iso_info_sensitivity_code();
    if (!code.has_value()) return std::nullopt;
    // The reference MakerNote parser (0x00e5ecf4..0x00e5f4fc) switches on the
    // twelfths-of-a-stop ISOInfo code: a handful of codes map to the rounded
    // marketing value, and every other code takes round(100 * 2^(code/12 - 5))
    // through Floor_uint32(x + 0.5). There is no nominal third-stop snap, so
    // Lo 1.0 off base 64 (code 40) is ISO 31, which is exactly the key the
    // Z 7 / D810-family BaselineExposure tables test for.
    const int raw = static_cast<int>(*code);
    switch (raw) {
    case 0x30: return 50;
    case 0x34: return 64;
    case 0x38: return 80;
    case 0x3c: return 100;
    case 0x40: return 125;
    case 0x44: return 160;
    case 0x94: return 16000;
    case 0x98: return 20000;
    case 0x9c: return 25600;
    case 0xa8: return 51200;
    case 0xb4: return 102400;
    default: break;
    }
    const double iso =
        std::exp2(static_cast<double>(raw) / 12.0 - 5.0) * 100.0 + 0.5;
    const auto value = static_cast<std::uint32_t>(iso);
    // Values outside 1..3276800 leave the field untouched.
    if (value < 1u || value > 0x320000u) return std::nullopt;
    return static_cast<int>(value);
}

std::string read_raw_exif_model(const std::string& path)
{
    // The camera resolver compares its literals against the EXIF Model field
    // verbatim, so this must be the spelling the body wrote, not a decoder's
    // cleaned-up rendering of it. LibRaw's `model` has already had prefixes
    // stripped and separators inserted -- `FinePix X100` arrives as `X100` and
    // `GFX100S` as `GFX 100S` -- which is exactly the spelling that never
    // matches.
    if (auto model = TiffMetadataReader(path).ascii_tag(0x0110u)) {
        if (!model->empty()) return *model;
    }
    // Panasonic RW2 puts 0x0055 where TIFF puts 42.
    if (auto model = TiffMetadataReader(path, true).ascii_tag(0x0110u)) {
        if (!model->empty()) return *model;
    }
    // Fujifilm RAF is not TIFF-shaped at all: the camera string sits in the
    // fixed header, 32 NUL-padded bytes after the 16-byte magic, the 4-byte
    // format version and the 8-byte camera number.
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    std::array<char, 0x3c> header{};
    if (!input.read(header.data(), header.size())) return {};
    static constexpr std::string_view kRafMagic = "FUJIFILMCCD-RAW ";
    if (std::string_view(header.data(), kRafMagic.size()) != kRafMagic)
        return {};
    return trimmed_ascii(std::string(header.data() + 0x1c, 32));
}

std::string resolve_format_family(
    const std::string& path,
    const CameraConfig* cameraConfig = nullptr)
{
    const std::string extension = lower_extension(path);
    if (extension == ".cr2") return "canon_cr2";
    if (extension == ".cr3") return "canon_cr3";
    if (extension == ".crw") return "canon_crw";
    if (extension == ".nef" || extension == ".nrw") return "nikon_nef";
    if (extension == ".erf") return "epson_raw";
    if (extension == ".raf") return "fuji_raw";
    if (extension == ".mef") return "mamiya_raw";
    if (extension == ".mrw") return "minolta_raw";
    if (extension == ".orf" || extension == ".ori") return "olympus_raw";
    if (extension == ".rw2" || extension == ".rwl") {
        // RWL is the Leica-branded RW2 container (same magic 85); the
        // rebadged bodies share their Panasonic twins' internal model ids.
        return "panasonic_raw";
    }
    if (extension == ".iiq") return "phase_one_raw";
    if (extension == ".srw") return "samsung_raw";
    if (extension == ".mos") return "leaf_raw";
    if (extension == ".kdc") return "kodak_raw_secondary";
    if (extension == ".srf") return "sony_raw_legacy";
    if (extension == ".sr2") return "sony_raw_modern";
    if (extension == ".arw") {
        // The two early Sony branches have direct, model-specific setters.
        // Later ARW files require private file-type/RawInfo selectors.
        if (cameraConfig != nullptr &&
            (cameraConfig->canonicalCamera == "Sony DSC-R1" ||
             cameraConfig->canonicalCamera == "SONY DSLR-A100")) {
            return "sony_raw_modern";
        }
        return "sony_arw";
    }
    if (extension == ".pef") return "pentax_raw";
    if (extension == ".raw" && cameraConfig != nullptr &&
        cameraConfig->canonicalCamera == "Contax N Digital") {
        return "contax_raw";
    }
    if (extension == ".raw" && cameraConfig != nullptr &&
        (cameraConfig->canonicalCamera.rfind("Panasonic ", 0) == 0 ||
         cameraConfig->canonicalCamera.rfind("Leica ", 0) == 0)) {
        // Pre-RW2 Panasonic bodies and their Leica twins ship .RAW files
        // in a TIFF-shaped container the RW2 metadata reader accepts (it
        // takes both TIFF magics), and their registry rules are scoped to
        // the same builder family. Arms that need the linearity-limit tags
        // fail closed when the old container lacks them; the neutrals arms
        // that cover these bodies do not read those tags.
        return "panasonic_raw";
    }
    return {};
}

std::string resolve_builder_mode(
    const std::string& formatFamily,
    const CameraConfig* cameraConfig = nullptr,
    bool canonReducedResolution = false)
{
    if (formatFamily == "canon_cr2") {
        // The reduced-resolution arm is the engine's w26 ("bvar5") branch: its
        // ISO->white table is a different table from the full-resolution one
        // (a 5D3 reads 11800 at ISO 160/320 where the Bayer table reads
        // 13000/13100), and the blacks and BaselineExposure mutator differ too.
        return canonReducedResolution ? "canon_builder_bvar5_true"
                                      : "ordinary_full_resolution_single_plane";
    }
    if (formatFamily == "canon_crw") {
        return "canon_crw_primary_decoded_single_plane";
    }
    if (formatFamily == "canon_cr3") {
        return "canon_cr3_main_image_single_plane";
    }
    if (formatFamily == "nikon_nef") return "nikon_builder_image";
    if (formatFamily == "epson_raw") return "epson_decoded_single_plane";
    if (formatFamily == "fuji_raw") return "fuji_builder_primary_output";
    if (formatFamily == "mamiya_raw") {
        // decode_raw rejects multi-plane input, so only this Mamiya ZD branch
        // can reach the current renderer.
        return "mamiya_zd_primary_single_plane";
    }
    if (formatFamily == "olympus_raw") {
        return "olympus_builder_primary_path";
    }
    if (formatFamily == "sony_arw") {
        // Deliberately empty. The generated registry scopes every Sony ARW
        // rule -- including the defined BaselineExposure tag- arm --
        // to mode "", so naming a mode here silently stops those rules from
        // matching. The linearization white is resolved by
        // resolve_sony_arw_linearization_white, which needs no mode string.
        return {};
    }
    if (formatFamily == "panasonic_raw") {
        return "panasonic_builder_primary_single_plane";
    }
    if (formatFamily == "phase_one_raw") {
        return "phase_one_primary_single_plane";
    }
    if (formatFamily == "samsung_raw") {
        return "samsung_builder_primary_output";
    }
    if (formatFamily == "minolta_raw" && cameraConfig != nullptr) {
        // the engine dispatches four RawInfo modes. WhiteLevel is model-specific but
        // invariant across all four; select an equivalent scope only after
        // checking that invariant in the generated registry.
        constexpr const char* kModes[] = {
            "minolta_builder_mode_1_phase_1", "minolta_builder_mode_2_phase_0",
            "minolta_builder_mode_3_phase_2", "minolta_builder_mode_4_phase_3"};
        std::optional<std::uint32_t> value;
        for (const char* mode : kModes) {
            const LinearizationWhiteRule* rule = find_linearization_white_rule(
                *cameraConfig, formatFamily, mode);
            if (rule == nullptr ||
                rule->kind != LinearizationWhiteRuleKind::Fixed ||
                rule->value == 0u) {
                return {};
            }
            if (!value.has_value()) value = rule->value;
            if (*value != rule->value) return {};
        }
        return kModes[0];
    }
    if (formatFamily == "sony_raw_modern" && cameraConfig != nullptr) {
        if (cameraConfig->canonicalCamera == "Sony DSC-R1") {
            return "sony_raw_dsc_r1_phase_0";
        }
        if (cameraConfig->canonicalCamera == "SONY DSLR-A100") {
            return "sony_raw_dslr_a100_phase_0";
        }
    }
    if (formatFamily == "contax_raw") {
        return "contax_decoded_full_resolution_single_plane";
    }
    if (formatFamily == "sony_raw_legacy") {
        return "sony_legacy_decoded_full_resolution_single_plane";
    }
    if (formatFamily == "pentax_raw") {
        // decode_raw has already rejected multi-plane/non-Bayer inputs.
        return "pentax_builder_primary_single_plane";
    }
    return {};
}
