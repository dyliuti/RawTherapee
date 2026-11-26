#include "pomraw/camera_compat.h"
#include "pomraw/float_compare.h"

#include "generated/camera_registry_chunks.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <limits>
#include <string_view>

namespace pomraw {
namespace {

bool ascii_equal_insensitive(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ac = static_cast<unsigned char>(a[i]);
        const auto bc = static_cast<unsigned char>(b[i]);
        if (std::tolower(ac) != std::tolower(bc)) return false;
    }
    return true;
}

std::string normalized_camera_identity(std::string_view value)
{
    std::string result;
    result.reserve(value.size());
    bool pendingSeparator = false;
    for (const unsigned char character : value) {
        if (character == '_' || std::isspace(character)) {
            pendingSeparator = !result.empty();
            continue;
        }
        if (pendingSeparator) result.push_back(' ');
        result.push_back(static_cast<char>(std::tolower(character)));
        pendingSeparator = false;
    }
    return result;
}

bool camera_identity_equal(std::string_view a, std::string_view b)
{
    return ascii_equal_insensitive(a, b) ||
           normalized_camera_identity(a) == normalized_camera_identity(b);
}

struct CropEntry {
    const char* make;
    const char* model;
    CameraCropOverride crop;
};

// Geometry compatibility retained from the corpus dimension audit. Most rows
// provide only dimensions. D610 also has an exact calibrated origin, so it
// must not be re-centered against LibRaw's area.
const std::array<CropEntry, 6> kCropEntries{
    {{"Nikon",
      "D610",
      {6016, 4016,
       "origin={8/1,6/1};size={6016/1,4016/1}",
       8, 6}},
     {"Nikon",
      "D90",
      {4288, 2848, "reference corpus output dimensions", std::nullopt,
       std::nullopt}},
     {"Sony",
      "ILCE-6300",
      {6000, 4000, "reference corpus output dimensions", std::nullopt,
       std::nullopt}},
     {"Sony",
      "ILCE-5000",
      {5456, 3632, "reference corpus output dimensions", std::nullopt,
       std::nullopt}},
     {"Sony",
      "ILCE-7M2",
      {6000, 4000, "reference corpus output dimensions", std::nullopt,
       std::nullopt}},
     {"Canon",
      "EOS-1Ds Mark III",
      {5616, 3744, "reference corpus output dimensions", std::nullopt,
       std::nullopt}}}};

const std::array<CanonCameraCalibrationReference, 3>
    kCanonCameraCalibrationReferences{
        {{"Canon EOS 5D Mark III",
          14,
          {{2052.0 / 1024.0, 1628.0 / 1024.0}},
          "round=10000"},
         {"Canon EOS 6D",
          18,
          {{2024.0 / 1024.0, 1664.0 / 1024.0}},
          "round=10000"},
         {"Canon EOS 5D Mark IV",
          15,
          {{2305.0 / 1024.0, 1259.0 / 1024.0}},
          "round=10000",
          true}}};

// Internal model ids for the Nikon Z-mount mirrorless bodies handled by
// the modern Nikon geometry path.
//
// verbatim in `exifModelString`, because for three bodies it is NOT the spaced
// canonical form:
//
// `NIKON Z5_2` @ (site )
// `NIKON Z6_3` @ (site )
// `Nikon Z50_2` @ (site )
//
// Those underscore forms are exactly what the bodies write into EXIF Model, so
// matching only the canonical name loses them: identity normalisation collapses
// `_`/whitespace but never inserts a separator, hence `Z50` never becomes
// `Z 50`. Losing the row means losing the internal model id, which means the
// routing mask cannot be consulted and base distortion is left on --
// wrong for and , whose mask bits are set.
const std::array<NikonModernModelReference, 15> kNikonModernModelReferences{{
    {"Nikon Z 5", "Nikon Z 5", 0x183,
     ""
     "name_rule"},
    {"Nikon Z 5 2", "NIKON Z5_2", 0x184,
     ""
     "name_rule"},
    {"Nikon Z 6", "Nikon Z 6", 0x185,
     ""
     "name_rule"},
    {"Nikon Z 6 2", "Nikon Z 6_2", 0x186,
     ""
     "name_rule"},
    {"Nikon Z 6 3", "NIKON Z6_3", 0x187,
     ""
     "name_rule"},
    {"Nikon Z 7", "Nikon Z 7", 0x188,
     ""
     "name_rule"},
    {"Nikon Z 7 2", "Nikon Z 7_2", 0x189,
     ""
     "name_rule"},
    {"Nikon Z 8", "Nikon Z 8", 0x18a,
     ""
     "name_rule"},
    {"Nikon Z 9", "NIKON Z 9", 0x18b,
     ""
     "name_rule"},
    {"Nikon Z 30", "Nikon Z 30", 0x18c,
     ""
     "name_rule"},
    {"Nikon Z 50", "Nikon Z 50", 0x18d,
     ""
     "name_rule"},
    {"Nikon Z 50 2", "Nikon Z50_2", 0x18e,
     ""
     "name_rule"},
    {"Nikon Z f", "Nikon Z f", 0x18f,
     ""
     "name_rule"},
    {"Nikon Z fc", "Nikon Z fc", 0x190,
     ""
     "name_rule"},
    {"Nikon ZR", "NIKON ZR", 0x191,
     ""
     "name_rule"},
}};

// `mov w9,#` . Bit i corresponds to internal model id
// + i; the `ccmp w8,#0,#4,ls` makes ids above miss.
constexpr int kNikonModernModelIdBegin = 0x183;
constexpr unsigned kNikonModernRoutingMask = 0x7bdbu;

// Panasonic RW2 embedded-distortion routing. The reference implementation
// tests the internal model id against a 63-bit mask based at id 0x1fd:
// a set bit means the distortion is diverted into a user-toggleable built-in
// lens profile (off in a default render) and the always-on radial stage gets an
// identity polynomial instead; a clear bit, or an id outside the range, means
// the real polynomial goes straight into the always-on stage.
constexpr int kPanasonicDistortionModelIdBegin = 0x1fd;
constexpr int kPanasonicDistortionModelIdSpan = 0x3e;
constexpr std::uint64_t kPanasonicDistortionToggleableMask =
    0x7E608000'0800340Dull;

struct PanasonicDistortionModelReference {
    // The literal the reference model dispatch compares the EXIF Model field
    // against (whole-string, case-insensitive). Keep the compare whole-string:
    // `DC-S5` is a prefix of `DC-S5M2`, and the two are different model ids.
    const char* exifModel;
    int internalModelId;
};

// Only the ids whose mask bit is set need a row: an unlisted body falls through
// to the always-on stage, which is also what a clear bit does. The mask, not
// the presence of a row, decides -- so adding a row cannot invert the meaning.
constexpr std::array<PanasonicDistortionModelReference, 26>
    kPanasonicDistortionModels{{
        {"DC-G9M2", 509},
        {"DC-G97", 511}, {"DC-G99M2", 511},
        {"DC-G100", 512}, {"DC-G110", 512}, {"DC-G100D", 512},
        {"DC-GH5M2", 519},
        {"DC-GH6", 521},
        {"DC-GH7", 522},
        {"DC-FZ80D", 536}, {"DC-FZ82D", 536}, {"DC-FZ85D", 536},
        {"DC-ZS80D", 556}, {"DC-TZ95D", 556}, {"DC-TZ96D", 556},
        {"DC-TZ99", 556}, {"DC-ZS99", 556},
        {"DC-S1M2", 562},
        {"DC-S1M2ES", 563},
        {"DC-S1RM2", 566},
        {"DC-S5", 567}, {"DC-S5D", 567},
        {"DC-S5M2", 568},
        {"DC-S5M2X", 569},
        {"DC-S9", 570},
        {"DC-L10", 571},
    }};

// Sony ARW embedded-distortion routing. The provider constructor loads the
// internal model id and runs three unsigned range tests over it, setting the
// distortion-kind enable byte when any of them passes:
//   sub w8,w8,#0x2e8 ; cmp w8,#2  ; csel -> 1
//   sub w11,w8,#0x2a3; cmp w11,#2 ; csel -> 1
//   sub w10,w8,#0x2ee; cmp w10,#0x10 ; csel -> 1
// The lateral-CA enable byte written immediately afterwards is a bare
// `sample count != 0` test with no model term, so CA is never gated here.
constexpr int kSonyEmbeddedDistortionRanges[3][2] = {
    {0x2a3, 0x2a4}, {0x2e8, 0x2e9}, {0x2ee, 0x2fd}};

struct SonyEmbeddedDistortionModelReference {
    // Whole-string, case-insensitive EXIF Model compare, as for Panasonic:
    // `DSC-RX100` is a prefix of `DSC-RX100M7A` and the two are different ids.
    const char* exifModel;
    int internalModelId;
};

// Only the bodies inside the ranges need a row -- an unlisted body has no id to
// test and takes the same "no distortion" outcome as an id that misses every
// range. The ranges above, not the presence of a row, decide.
//
// Two rows carry an id the reference data does not pin individually. The record
// for the HX9x pair spans both 0x2a3 and 0x2a4 without saying which variant
// selects which, and the ZV-1 row is matched by the EXIF Model literal the body
// writes ("ZV-1") while the reference build spells that entry "DCZV1B"
// internally. Both ids sit inside the same accepted range, so neither
// uncertainty can change this predicate's answer; they are called out so nobody
// mistakes them for verified assignments.
constexpr std::array<SonyEmbeddedDistortionModelReference, 20>
    kSonyEmbeddedDistortionModels{{
        {"DSC-HX99", 675},
        {"DSC-HX95", 676},
        {"DSC-RX0", 744},
        {"DSC-RX0M2", 745},
        {"DSC-RX10", 750},
        {"DSC-RX10M2", 751},
        {"DSC-RX10M3", 752},
        {"DSC-RX10M4", 753},
        {"DSC-RX100", 754},
        {"DSC-RX100M2", 755},
        {"DSC-RX100M3", 756},
        {"DSC-RX100M4", 757},
        {"DSC-RX100M5", 758},
        {"DSC-RX100M5A", 759},
        {"DSC-RX100M6", 760},
        {"DSC-RX100M7", 761},
        {"DSC-RX100M7A", 762},
        {"ZV-1", 763},
        {"ZV-1A", 764},
        {"ZV-1M2", 765},
    }};

// The id groups the embedded-profile geometry builder actually services, read
// off its entry dispatch:
//   sub w9,w8,#0x183 ; cmp w9,#0xf  ; b.lo <Z arm>
//   sub w9,w8,#0x192 ; cmp w9,#3    ; b.lo <compact arm>
//   sub w9,w8,#0x139 ; cmp w9,#2    ; b.lo <compact arm>
//   cmp w8,#0x195    ; b.ne <epilogue>
// 0x183..0x191, 0x192..0x194 and 0x195 are contiguous, so the serviced set is
// {0x139,0x13a} together with 0x183..0x195.
constexpr int kNikonEmbeddedGeometryCompactLowBegin = 0x139;
constexpr int kNikonEmbeddedGeometryCompactLowEnd = 0x13a;
constexpr int kNikonEmbeddedGeometryMainBegin = 0x183;
constexpr int kNikonEmbeddedGeometryMainEnd = 0x195;

double round_dng_camera_calibration(double value)
{
    return std::floor(value * 10000.0 + 0.5) / 10000.0;
}

} // namespace

const CameraConfig* find_camera_config(
    const std::string& make,
    const std::string& model)
{
    const std::string combined = make.empty() ? model : make + " " + model;
    // Registry order is significant: the first identity match wins, exactly
    // as it did when all entries lived in one array.
    for (const registry::ChunkView& chunk : registry::chunks()) {
        for (std::size_t i = 0; i < chunk.size; ++i) {
            const CameraConfig& config = chunk.data[i].config;
            if (camera_identity_equal(config.canonicalCamera, model) ||
                camera_identity_equal(config.canonicalCamera, combined)) {
                return &config;
            }
        }
    }
    return nullptr;
}

const CameraConfig* find_camera_config(
    const std::string& make,
    const std::string& model,
    const std::string& exifModel)
{
    // The reference compare is whole-string and case-insensitive on the Model
    // field alone -- no make prefix, no separator normalisation -- so this pass
    // is deliberately stricter than camera_identity_equal. Anything it does not
    // resolve falls through to the display-name match, which is all the records
    // whose model id has not been recovered yet still have.
    if (!exifModel.empty()) {
        for (const registry::ChunkView& chunk : registry::chunks()) {
            for (std::size_t i = 0; i < chunk.size; ++i) {
                const CameraConfig& config = chunk.data[i].config;
                for (const std::string& spelling : config.exifModelStrings) {
                    if (ascii_equal_insensitive(spelling, exifModel)) {
                        return &config;
                    }
                }
            }
        }
    }
    return find_camera_config(make, model);
}

std::size_t camera_registry_size()
{
    return registry::entry_count();
}

const CameraConfig* camera_config_at(std::size_t index)
{
    return registry::entry_at(index);
}

std::optional<std::uint32_t> resolve_linearization_white(
    const CameraConfig& config,
    int iso,
    int rawBitDepth)
{
    if (config.linearizationWhite.has_value()) {
        return config.linearizationWhite;
    }
    for (const LinearizationWhiteSelectorEntry& entry :
         config.linearizationWhiteByIso) {
        if (entry.iso == iso) return entry.white;
    }
    for (const LinearizationWhiteIsoRangeEntry& entry :
         config.linearizationWhiteByIsoRange) {
        if (iso >= entry.minimumIso && iso <= entry.maximumIso) {
            return entry.white;
        }
    }
    for (const LinearizationWhiteBitDepthEntry& entry :
         config.linearizationWhiteByBitDepth) {
        if (entry.rawBitDepth == rawBitDepth) return entry.white;
    }
    if (rawBitDepth > 0 &&
        config.linearizationWhiteBitDepthFallback.has_value()) {
        return config.linearizationWhiteBitDepthFallback;
    }
    return std::nullopt;
}

namespace {

// The mutator turns the four per-channel black levels into one uint32 via
// floor(mean + 0.5) clamped at 0, failing hard at 2^32. Because that failure
// is hard, a port that cannot reproduce the value must fail closed instead of
// substituting 0.
std::optional<std::uint32_t> canon_mutator_black_floor(
    const std::array<double, 4>& blacks)
{
    const double mean = (blacks[0] + blacks[1] + blacks[2] + blacks[3]) * 0.25;
    if (!std::isfinite(mean)) return std::nullopt;
    double shifted = mean + 0.5;
    if (shifted < 0.0) shifted = 0.0;
    if (shifted >= 4294967296.0) return std::nullopt;
    return static_cast<std::uint32_t>(shifted);
}

std::optional<std::uint32_t> canon_baseline_white(
    const BaselineExposureWhiteOperand& operand,
    const BaselineExposureInputs& inputs)
{
    if (operand.source == BaselineExposureWhiteSource::Constant) {
        return operand.value > 0u ? std::optional<std::uint32_t>{operand.value}
                                  : std::nullopt;
    }
    const std::optional<std::uint32_t>& colorDataWhite =
        operand.colorDataWhiteSource == ColorDataWhiteSource::NormalWhiteLevel
            ? inputs.colorDataNormalWhiteLevel
            : inputs.colorDataSpecularWhiteLevel;
    if (operand.colorDataWhiteSource == ColorDataWhiteSource::NotUsed ||
        !colorDataWhite.has_value() || *colorDataWhite == 0u ||
        operand.cap == 0u) {
        return std::nullopt;
    }
    return std::min(*colorDataWhite, operand.cap);
}

// The unsigned-rational setter picks its own denominator when the
// caller passes 0, then floors `value * denominator + 0.5`. The reduction loop
// that follows divides numerator and denominator by the same factor, so it
// cannot change the ratio the gate then reads back.
std::optional<double> canon_store_unsigned_rational(double value)
{
    if (!std::isfinite(value)) return std::nullopt;
    if (!(value > 0.0)) return 0.0; // stores 0/1 and keeps going
    std::uint32_t denominator = value < 1.0 ? 0x40000000u : 0x8000u;
    if (value >= 32768.0) denominator = 1u;
    const double scaled = value * static_cast<double>(denominator) + 0.5;
    if (scaled >= 4294967296.0) return std::nullopt;
    const auto numerator =
        static_cast<std::uint32_t>(scaled < 0.0 ? 0.0 : scaled);
    return static_cast<double>(numerator) / static_cast<double>(denominator);
}

// Gate stores negative+ only for a non-zero denominator whose
// value satisfies 0 < value <= 1. Judged per value, never per arm.
bool canon_shadow_scale_gate_accepts(
    std::uint32_t numerator,
    std::uint32_t denominator)
{
    if (denominator == 0u) return false;
    const double value =
        static_cast<double>(numerator) / static_cast<double>(denominator);
    return value > 0.0 && value <= 1.0;
}

// One mutator call: BaselineExposure += log2((actual - blk) / (reference -
// blk)), and ShadowScale is rewritten by the same ratio. Equal reference and
// actual whites are an exact no-op that writes neither field.
std::optional<BaselineExposureOutcome> canon_mutator(
    std::uint32_t referenceWhite,
    std::uint32_t actualWhite,
    const BaselineExposureInputs& inputs)
{
    BaselineExposureOutcome outcome;
    if (referenceWhite == actualWhite) return outcome;
    if (!inputs.hasCanonChannelBlacks) return std::nullopt;
    const auto black = canon_mutator_black_floor(inputs.canonChannelBlacks);
    if (!black.has_value()) return std::nullopt;
    // The subtraction happens in uint32 before converting to double, so a
    // black above the white wraps rather than going negative.
    const std::uint32_t referenceSpan = referenceWhite - *black;
    const std::uint32_t actualSpan = actualWhite - *black;
    if (referenceSpan == 0u || actualSpan == 0u) return std::nullopt;
    const double ratio =
        static_cast<double>(actualSpan) / static_cast<double>(referenceSpan);
    const double delta = std::log2(ratio);
    if (!std::isfinite(delta)) return std::nullopt;
    outcome.deltaEv = static_cast<float>(delta);

    if (pomraw::exact_eq(inputs.shadowScale, 1.0)) {
        // The exact-1.0 fast path stores the span pair verbatim.
        if (!canon_shadow_scale_gate_accepts(actualSpan, referenceSpan)) {
            return outcome;
        }
        outcome.hasShadowScale = true;
        outcome.shadowScale = static_cast<double>(actualSpan) /
                              static_cast<double>(referenceSpan);
        return outcome;
    }
    const auto stored =
        canon_store_unsigned_rational(inputs.shadowScale * ratio);
    if (!stored.has_value()) return std::nullopt;
    if (!(*stored > 0.0) || *stored > 1.0) return outcome;
    outcome.hasShadowScale = true;
    outcome.shadowScale = *stored;
    return outcome;
}

std::optional<std::uint32_t> canon_iso_table_white(
    const std::vector<BaselineExposureIsoWhiteEntry>& table,
    int iso)
{
    // Both scans in throw when the key is absent, so an unmatched
    // ISO is a hard failure rather than a fallback.
    for (const BaselineExposureIsoWhiteEntry& entry : table) {
        if (entry.iso == iso) {
            return entry.white > 0u ? std::optional<std::uint32_t>{entry.white}
                                    : std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<BaselineExposureOutcome> canon_baseline_body(
    const BaselineExposureBody& body,
    const BaselineExposureInputs& inputs,
    int selectorIso,
    int referenceSelectorIso)
{
    BaselineExposureOutcome outcome;
    switch (body.kind) {
    case BaselineExposureBodyKind::None:
        return outcome;
    case BaselineExposureBodyKind::WhiteRatio: {
        const auto actual = canon_baseline_white(body.actualWhite, inputs);
        if (!actual.has_value() || body.referenceWhite == 0u) {
            return std::nullopt;
        }
        return canon_mutator(body.referenceWhite, *actual, inputs);
    }
    case BaselineExposureBodyKind::IsoTableWhiteRatio: {
        const auto reference =
            canon_iso_table_white(body.isoWhiteTable, referenceSelectorIso);
        const auto actual =
            canon_iso_table_white(body.isoWhiteTable, selectorIso);
        if (!reference.has_value() || !actual.has_value()) {
            return std::nullopt;
        }
        return canon_mutator(*reference, *actual, inputs);
    }
    case BaselineExposureBodyKind::IsoDelta:
        outcome.deltaEv = body.deltaEv;
        if (body.hasShadowScale &&
            canon_shadow_scale_gate_accepts(
                body.shadowScaleNumerator, body.shadowScaleDenominator)) {
            outcome.hasShadowScale = true;
            outcome.shadowScale =
                static_cast<double>(body.shadowScaleNumerator) /
                static_cast<double>(body.shadowScaleDenominator);
        }
        return outcome;
    }
    return std::nullopt;
}

const BaselineExposureIsoInterval* canon_baseline_interval(
    const BaselineExposureRule& rule,
    int selectorIso)
{
    for (const BaselineExposureIsoInterval& interval : rule.isoIntervals) {
        if (selectorIso < interval.isoFrom) continue;
        if (interval.hasIsoThrough && selectorIso > interval.isoThrough) {
            continue;
        }
        return &interval;
    }
    return nullptr;
}

// Run a rule's stage-1 body and, for CR3, the white-mutator tail that follows
// it. The two dispatches are separate passes over the same negative, and
// BaselineExposure is stored as a rational with denominator 100 between them, so
// stage 2 reads a value already rounded to 1/100 -- summing the raw deltas
// instead would drift by up to half a hundredth. Stage 1's ShadowScale is
// likewise visible to stage 2, which is what moves the mutator off its
// exact-1.0 fast path onto the multiply arm.
std::optional<BaselineExposureOutcome> canon_baseline_chain(
    const BaselineExposureBody& firstBody,
    const BaselineExposureRule& rule,
    const BaselineExposureInputs& inputs,
    int selectorIso,
    int referenceSelectorIso)
{
    const auto staged = canon_baseline_body(
        firstBody, inputs, selectorIso, referenceSelectorIso);
    if (!staged.has_value()) return std::nullopt;
    if (!rule.hasSecondStage) return staged;

    const float stagedEv = quantize_baseline_exposure(
        inputs.baselineExposureEv + staged->deltaEv);
    BaselineExposureInputs tailInputs = inputs;
    tailInputs.baselineExposureEv = stagedEv;
    if (staged->hasShadowScale) tailInputs.shadowScale = staged->shadowScale;
    const auto tail = canon_baseline_body(
        rule.secondStageBody, tailInputs, selectorIso, referenceSelectorIso);
    if (!tail.has_value()) return std::nullopt;

    BaselineExposureOutcome combined;
    // The caller quantizes the value it finally stores, so the delta reported
    // here keeps the tail unrounded and only carries stage 1's quantization.
    combined.deltaEv = (stagedEv - inputs.baselineExposureEv) + tail->deltaEv;
    // Whichever stage wrote ShadowScale last is the one left behind.
    if (tail->hasShadowScale) {
        combined.hasShadowScale = true;
        combined.shadowScale = tail->shadowScale;
    } else if (staged->hasShadowScale) {
        combined.hasShadowScale = true;
        combined.shadowScale = staged->shadowScale;
    }
    return combined;
}

// Canon's reduced-resolution (sRAW/mRAW) arm has no BaselineExposure rule of
// its own in the registry, but the engine still runs one: 0x00d26108 picks a
// table with `cbz w26` and hands it to 0x00d281d0, which looks the reference
// ISO (w4 = 0x64) and the frame's own ISO up in that pair table and tail-calls
// the white-ratio mutator 0x008cbdd0 with the two whites. 0x00d281d0 writes
// nothing itself -- the linearization white comes from a *different* pass
// (0x00d26f80 selects the same two tables with the same `cbz w26`, 0x00d272c8
// looks the ISO up through 0x00d285e4 and calls SetWhiteLevel at 0x01460030),
// which is why the same table feeds both the white and the ratio.
//
// w26 is set at 0x00d2331c by comparing {SamplesPerPixel, BitsPerSample x3}
// against the constants {3, 15, 15, 15} at 0x054cda90 -- i.e. w26 == 1 is
// exactly the sRAW/mRAW SOF3 signature (3 components at 15 bits) that
// raw_decoder.cpp detects, and that arm passes `movi d0, #0` where the Bayer
// arm passes the per-channel black mean.
//
// Without this half the arm normalises by table[ISO] and never divides the
// ratio back out, so a body whose reduced-resolution table is not flat across
// ISO renders at the wrong exposure: a 5D3 at ISO 320 reads 11800 where the
// same table's ISO 100 entry is 13000, and the net denominator PRO ends up
// with is table[100] - blk, not table[ISO] - blk.
//
// Rule 69.I: the whites, the 0x64 reference ISO and the zero black all come
// from the disassembly and the registry's own tables; nothing here is fitted.
std::optional<BaselineExposureOutcome> canon_reduced_resolution_white_ratio(
    const CameraConfig& config,
    const BaselineExposureInputs& inputs)
{
    if (!ascii_equal_insensitive(inputs.formatFamily, "canon_cr2") ||
        !ascii_equal_insensitive(inputs.mode, "canon_builder_bvar5_true")) {
        return std::nullopt;
    }
    if (find_linearization_white_rule(
            config, inputs.formatFamily, inputs.mode) == nullptr) {
        return std::nullopt;
    }
    LinearizationWhiteInputs whiteInputs;
    whiteInputs.formatFamily = inputs.formatFamily;
    whiteInputs.mode = inputs.mode;
    whiteInputs.canonHighlightTonePriority = inputs.canonHighlightTonePriority;
    whiteInputs.iso = inputs.iso;
    const auto actual = resolve_linearization_white(config, whiteInputs);
    // w4 = #0x64 at 0x00d26324 and 0x00d2632c alike: the reference key is the
    // literal ISO 100 row, shifted by the same HighlightTonePriority byte the
    // white lookup already applies to the actual key.
    whiteInputs.iso = 100;
    const auto reference = resolve_linearization_white(config, whiteInputs);
    if (!actual.has_value() || !reference.has_value()) return std::nullopt;
    BaselineExposureInputs zeroBlack = inputs;
    zeroBlack.hasCanonChannelBlacks = true;
    zeroBlack.canonChannelBlacks = {{0.0, 0.0, 0.0, 0.0}};
    return canon_mutator(*reference, *actual, zeroBlack);
}

} // namespace

const BaselineExposureRule* find_baseline_exposure_rule(
    const CameraConfig& config,
    const std::string& formatFamily,
    const std::string& mode)
{
    for (const BaselineExposureRule& rule : config.baselineExposureRules) {
        if (ascii_equal_insensitive(rule.formatFamily, formatFamily) &&
            ascii_equal_insensitive(rule.mode, mode)) {
            return &rule;
        }
    }
    return nullptr;
}

std::optional<float> resolve_baseline_exposure_adjustment(
    const CameraConfig& config,
    const std::string& formatFamily,
    const std::string& mode,
    int iso)
{
    BaselineExposureInputs inputs;
    inputs.formatFamily = formatFamily;
    inputs.mode = mode;
    inputs.iso = iso;
    return resolve_baseline_exposure_adjustment(config, inputs);
}

std::optional<float> resolve_baseline_exposure_adjustment(
    const CameraConfig& config,
    const BaselineExposureInputs& inputs)
{
    const auto outcome = resolve_baseline_exposure_outcome(config, inputs);
    if (!outcome.has_value()) return std::nullopt;
    return outcome->deltaEv;
}

namespace {

std::optional<BaselineExposureOutcome> resolve_baseline_exposure_rule_outcome(
    const CameraConfig& config,
    const BaselineExposureInputs& inputs)
{
    const BaselineExposureRule* rule =
        find_baseline_exposure_rule(config, inputs.formatFamily, inputs.mode);
    if (rule == nullptr) {
        return canon_reduced_resolution_white_ratio(config, inputs);
    }

    BaselineExposureOutcome outcome;
    switch (rule->kind) {
    case BaselineExposureRuleKind::NoAdjustment:
        return outcome;
    case BaselineExposureRuleKind::ExactIsoDelta:
        for (const BaselineExposureIsoDeltaEntry& entry : rule->isoDeltas) {
            if (entry.iso == inputs.iso) {
                outcome.deltaEv = entry.deltaEv;
                return outcome;
            }
        }
        return outcome;
    case BaselineExposureRuleKind::IsoAboveDelta:
        outcome.deltaEv = inputs.iso > rule->thresholdIso ? rule->deltaEv : 0.f;
        return outcome;
    case BaselineExposureRuleKind::IsoAtMostDelta:
        outcome.deltaEv =
            inputs.iso <= rule->thresholdIso ? rule->deltaEv : 0.f;
        return outcome;
    case BaselineExposureRuleKind::MetadataUint16Log2Delta: {
        if (rule->metadataTag != 0x7316u || !inputs.sonyTag7316.has_value() ||
            rule->minimumValue == 0u ||
            rule->maximumValue < rule->minimumValue ||
            rule->identityValue == 0u) {
            return std::nullopt;
        }
        const std::uint16_t raw = *inputs.sonyTag7316;
        if (raw == rule->identityValue) return outcome;
        const std::uint16_t value =
            std::clamp(raw, rule->minimumValue, rule->maximumValue);
        outcome.deltaEv = static_cast<float>(std::log2(
            static_cast<double>(value) /
            static_cast<double>(rule->identityValue)));
        return outcome;
    }
    case BaselineExposureRuleKind::OlympusSensorCalibrationLog2: {
        if (rule->metadataTag != 0x0805u || rule->identityValue == 0u ||
            !inputs.olympusSensorCalibration1.has_value()) {
            return std::nullopt;
        }
        const std::uint32_t calibration = *inputs.olympusSensorCalibration1;
        // The arm's first instruction is a `cbz` on the calibration word: a
        // zero leaves the field exactly as the adapter wrote it.
        if (calibration == 0u) return outcome;
        // Mirror the builder's own arithmetic rather than calling log2: it
        // divides by the tag denominator, takes a natural log, and divides by
        // the double whose bits are 0xbfe62e42fefa39ef, so the sign comes out
        // of the divisor and not out of an inverted ratio.
        constexpr double kNegativeLn2 = -0.69314718055994531;
        const double term =
            std::log(
                static_cast<double>(calibration) /
                static_cast<double>(rule->identityValue)) /
            kNegativeLn2;
        // The write is absolute, not additive: report the difference from the
        // value standing in the field so the shared caller still applies one
        // delta and quantizes once.
        outcome.deltaEv = static_cast<float>(
            static_cast<double>(rule->deltaEv) + term -
            static_cast<double>(inputs.baselineExposureEv));
        return outcome;
    }
    case BaselineExposureRuleKind::CanonWhiteRatioLog2:
    case BaselineExposureRuleKind::CanonIsoTableWhiteRatioLog2:
    case BaselineExposureRuleKind::CanonIsoPiecewise: {
        // The builder arms shift the selector ISO by the HTP byte before any
        // comparison, exactly as the linearization-white rules do.
        int selectorIso = inputs.iso;
        int referenceSelectorIso = 0;
        bool shiftEnabled = false;
        if (rule->shiftIsoByHighlightTonePriority) {
            switch (rule->highlightTonePriorityPredicate) {
            case HighlightTonePriorityPredicate::SourceIsNonZero:
                shiftEnabled = inputs.canonHighlightTonePriority != 0;
                break;
            case HighlightTonePriorityPredicate::SourceEqualsOne:
                shiftEnabled = inputs.canonHighlightTonePriority == 1;
                break;
            case HighlightTonePriorityPredicate::UnreachableProducer:
                shiftEnabled = false;
                break;
            case HighlightTonePriorityPredicate::NotUsed:
                return std::nullopt;
            }
            if (shiftEnabled) selectorIso >>= 1;
        }
        if (rule->kind ==
            BaselineExposureRuleKind::CanonIsoTableWhiteRatioLog2) {
            // The wrapper shifts the reference ISO by the same
            // byte, so both keys move together.
            referenceSelectorIso = rule->body.referenceIso;
            if (shiftEnabled) referenceSelectorIso >>= 1;
        }
        if (rule->kind == BaselineExposureRuleKind::CanonIsoPiecewise) {
            const BaselineExposureIsoInterval* interval =
                canon_baseline_interval(*rule, selectorIso);
            if (interval == nullptr) return std::nullopt;
            return canon_baseline_chain(
                interval->body, *rule, inputs, selectorIso,
                referenceSelectorIso);
        }
        return canon_baseline_chain(
            rule->body, *rule, inputs, selectorIso, referenceSelectorIso);
    }
    }
    return std::nullopt;
}

} // namespace

// The reduced-resolution pedestal, read straight off 0x00d268d8-0x00d26924 in
// the levels pass (the same function that later picks the linearization white
// with `cbz w26`):
//
//     w8 = byte[metadata + 0xe70]           // HighlightTonePriority shift
//     d0 = (w8 != 0) ? 1.0 : 0.0
//     d1 = d0 + 0.35                        // 0x3fd6666666666666
//     d9 = (w26 != 0) ? d1 : d0             // sRAW/mRAW takes the +0.35 arm
//     if (d9 != 0.0)
//         set(negative + 0x138, get(negative + 0x138) + d9, /*denom=*/100)
//
// This is straight-line code -- no branch guards it -- so every frame whose
// w26 is set (the SOF3 signature of three 15-bit components, i.e. sRAW/mRAW)
// gets +0.35 EV of BaselineExposure on top of whatever the per-model white
// ratio arm contributed. The `d0` half is the HighlightTonePriority term we
// already model in resolve_canon_highlight_tone_priority_term(), which is why
// only the 0.35 is added here; adding both would double-count HTP frames.
//
// Rule 69.I: 0.35 is the literal double built at 0x00d268ec-0x00d268f4
// (0x3fd6666666666666), not a fitted offset. Do not confuse it with the 0.85
// at 0x00d26884 (0x3feb333333333333), which scales negative+0xf0 instead.
std::optional<BaselineExposureOutcome> resolve_baseline_exposure_outcome(
    const CameraConfig& config,
    const BaselineExposureInputs& inputs)
{
    auto outcome = resolve_baseline_exposure_rule_outcome(config, inputs);
    if (!outcome.has_value()) return outcome;
    if (ascii_equal_insensitive(inputs.formatFamily, "canon_cr2") &&
        ascii_equal_insensitive(inputs.mode, "canon_builder_bvar5_true")) {
        outcome->deltaEv += 0.35f;
    }
    return outcome;
}

float quantize_baseline_exposure(float exposureEv)
{
    if (!std::isfinite(exposureEv)) return exposureEv;
    return static_cast<float>(
        std::round(static_cast<double>(exposureEv) * 100.0) / 100.0);
}

CanonHighlightTonePriorityTerm resolve_canon_highlight_tone_priority_term(
    int highlightTonePriority)
{
    CanonHighlightTonePriorityTerm term;
    // The consumer tests the HighlightTonePriority field for equality with 1.
    // That field is already a boolean: both of its producers normalise it
    // (CustomFunctions2 record 0x0203 == 1, LightingOpt int 3 != 0), so the
    // strict comparison and a non-zero test agree for every reachable value.
    // The caller must therefore pass the normalised byte, not a raw MakerNote
    // reading.
    if (highlightTonePriority != 1) return term;
    term.applies = true;
    term.deltaEv = 1.f;
    // The term stages `exp2(-ev)` as the ShadowScale candidate; the inlined
    // copies hardcode the same 0.5 rational for ev = 1.
    term.shadowScale = std::exp2(-static_cast<double>(term.deltaEv));
    return term;
}

const LinearizationWhiteRule* find_linearization_white_rule(
    const CameraConfig& config,
    const std::string& formatFamily,
    const std::string& mode)
{
    for (const LinearizationWhiteRule& rule : config.linearizationWhiteRules) {
        if (ascii_equal_insensitive(rule.formatFamily, formatFamily) &&
            ascii_equal_insensitive(rule.mode, mode)) {
            return &rule;
        }
    }
    return nullptr;
}

namespace {

std::optional<std::uint32_t> raw_bit_depth_maximum(int rawBitDepth)
{
    if (rawBitDepth <= 0 || rawBitDepth >= 32) return std::nullopt;
    return (std::uint32_t{1} << static_cast<unsigned>(rawBitDepth)) - 1u;
}

std::optional<std::uint32_t> scaled_raw_bit_depth_maximum(
    const LinearizationWhiteRule& rule,
    int rawBitDepth)
{
    const auto maximum = raw_bit_depth_maximum(rawBitDepth);
    if (!maximum.has_value() || rule.scaleNumerator == 0u ||
        rule.scaleDenominator == 0u) {
        return std::nullopt;
    }
    const std::uint64_t product =
        static_cast<std::uint64_t>(*maximum) * rule.scaleNumerator;
    std::uint64_t rounded = product / rule.scaleDenominator;
    const std::uint64_t remainder = product % rule.scaleDenominator;
    if (remainder * 2u >= rule.scaleDenominator) ++rounded;
    if (rounded > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(rounded);
}

std::optional<std::uint32_t> iso_table_value(
    const std::vector<LinearizationWhiteSelectorEntry>& table,
    int iso)
{
    for (const LinearizationWhiteSelectorEntry& entry : table) {
        if (entry.iso == iso) return entry.white;
    }
    return std::nullopt;
}

std::optional<std::uint32_t> bit_depth_table_value(
    const LinearizationWhiteRule& rule,
    int rawBitDepth)
{
    if (rawBitDepth <= 0) return std::nullopt;
    for (const LinearizationWhiteBitDepthEntry& entry : rule.bitDepthTable) {
        if (entry.rawBitDepth == rawBitDepth) return entry.white;
    }
    return rule.bitDepthDefaultWhite;
}

} // namespace

std::optional<std::uint32_t> resolve_linearization_white(
    const CameraConfig& config,
    const LinearizationWhiteInputs& inputs)
{
    const LinearizationWhiteRule* rule =
        find_linearization_white_rule(config, inputs.formatFamily, inputs.mode);
    if (rule == nullptr) return std::nullopt;

    int selectorIso = inputs.iso;
    if (rule->shiftIsoByHighlightTonePriority) {
        bool enabled = false;
        switch (rule->highlightTonePriorityPredicate) {
        case HighlightTonePriorityPredicate::SourceIsNonZero:
            enabled = inputs.canonHighlightTonePriority != 0;
            break;
        case HighlightTonePriorityPredicate::SourceEqualsOne:
            enabled = inputs.canonHighlightTonePriority == 1;
            break;
        case HighlightTonePriorityPredicate::UnreachableProducer:
            enabled = false;
            break;
        case HighlightTonePriorityPredicate::NotUsed:
            return std::nullopt;
        }
        if (enabled) selectorIso >>= 1;
    }

    switch (rule->kind) {
    case LinearizationWhiteRuleKind::Fixed:
        return rule->value > 0u ? std::optional<std::uint32_t>{rule->value}
                                : std::nullopt;
    case LinearizationWhiteRuleKind::RawBitDepthMaximum:
        return raw_bit_depth_maximum(inputs.rawBitDepth);
    case LinearizationWhiteRuleKind::ScaledRawBitDepthMaximum:
        return scaled_raw_bit_depth_maximum(*rule, inputs.rawBitDepth);
    case LinearizationWhiteRuleKind::RawBitDepthMapWithDefault:
        return bit_depth_table_value(*rule, inputs.rawBitDepth);
    case LinearizationWhiteRuleKind::RawWidthThresholdWithBitDepthFallback:
        if (inputs.rawWidth <= 0 || rule->maximumRawWidth <= 0 ||
            rule->value == 0u) {
            return std::nullopt;
        }
        if (inputs.rawWidth <= rule->maximumRawWidth) return rule->value;
        return bit_depth_table_value(*rule, inputs.rawBitDepth);
    case LinearizationWhiteRuleKind::MinimumOfColorDataWhiteAndCap: {
        // the engine reads one field, metadata+, but which ColorData word the
        // producer copied into it is a per-model decision. Consume exactly the
        // field the rule names; a missing one fails closed.
        const std::optional<std::uint32_t>& colorDataWhite =
            rule->colorDataWhiteSource == ColorDataWhiteSource::NormalWhiteLevel
                ? inputs.colorDataNormalWhiteLevel
                : inputs.colorDataSpecularWhiteLevel;
        if (rule->colorDataWhiteSource == ColorDataWhiteSource::NotUsed ||
            !colorDataWhite.has_value() || *colorDataWhite == 0u ||
            rule->value == 0u) {
            return std::nullopt;
        }
        return std::min(*colorDataWhite, rule->value);
    }
    case LinearizationWhiteRuleKind::ExactIsoLookup:
        return iso_table_value(rule->table, selectorIso);
    case LinearizationWhiteRuleKind::IsoMapWithDefault:
        if (const auto selected = iso_table_value(rule->table, selectorIso)) {
            return selected;
        }
        if (rule->defaultWhiteIsRawBitDepthMaximum) {
            return raw_bit_depth_maximum(inputs.rawBitDepth);
        }
        return rule->defaultWhite;
    case LinearizationWhiteRuleKind::IsoThreshold:
        if (rule->value == 0u || rule->alternateValue == 0u) {
            return std::nullopt;
        }
        return selectorIso <= rule->maximumIso ? rule->value
                                               : rule->alternateValue;
    case LinearizationWhiteRuleKind::ImageMaximumWithMinimum: {
        if (!inputs.imageMaximum.has_value() || rule->value == 0u) {
            return std::nullopt;
        }
        std::uint32_t minimum = 0u;
        if (const auto selected = iso_table_value(rule->table, selectorIso)) {
            minimum = *selected;
        } else if (rule->defaultWhite.has_value()) {
            minimum = *rule->defaultWhite;
        } else {
            return std::nullopt;
        }
        return std::max(std::min(*inputs.imageMaximum, rule->value), minimum);
    }
    case LinearizationWhiteRuleKind::SonyArwPriorityTree: {
        // Sony ARW builder white dispatch: the file type selects the
        // fundamental white strategy; the model's post-decoder membership
        // determines whether the DNG WhiteLevel tag or a model scalar is used
        // for the base file types (0/1/2/3/5).
        if (!inputs.sonyRawFileType.has_value()) return std::nullopt;
        const int fileType = *inputs.sonyRawFileType;
        if (fileType == 4) return std::uint32_t{4095u};
        if (fileType == 6) return std::uint32_t{32800u};
        if (rule->isPostDecoderWhite) {
            // Floor_uint32(DNG WhiteLevel ); absent-tag default is
            // 2^BitsPerSample - 1 (the fixup ).
            if (inputs.dngWhiteLevel.has_value()) {
                return *inputs.dngWhiteLevel;
            }
            if (inputs.rawBitDepth > 0 && inputs.rawBitDepth < 32) {
                return (1u << static_cast<unsigned>(inputs.rawBitDepth)) - 1u;
            }
            return std::nullopt;
        }
        // Non-post-decoder models: ftype 0/2 use the model scalar.
        if (fileType == 0 || fileType == 2) {
            return rule->modelScalarWhite > 0u
                       ? std::optional<std::uint32_t>{rule->modelScalarWhite}
                       : std::nullopt;
        }
        // ftype 1/3/5 for non-post-decoder models resolve to 4095.
        return std::uint32_t{4095u};
    }
    }
    return std::nullopt;
}

std::optional<ActiveAreaRule> resolve_active_area(
    const CameraConfig& config,
    const std::string& formatFamily,
    const std::string& mode,
    int rawWidth,
    int rawHeight)
{
    for (const ActiveAreaRule& rule : config.activeAreas) {
        if (!ascii_equal_insensitive(rule.formatFamily, formatFamily) ||
            !ascii_equal_insensitive(rule.mode, mode)) {
            continue;
        }
        if ((rule.minimumRawWidth > 0 && rawWidth < rule.minimumRawWidth) ||
            (rule.minimumRawHeight > 0 && rawHeight < rule.minimumRawHeight) ||
            (rule.excludedRawWidth > 0 && rawWidth == rule.excludedRawWidth)) {
            continue;
        }
        ActiveAreaRule resolved = rule;
        switch (rule.kind) {
        case ActiveAreaRuleKind::Fixed:
            if (rule.rawWidth != rawWidth || rule.rawHeight != rawHeight) {
                continue;
            }
            break;
        case ActiveAreaRuleKind::RawBoundsWithFixedTopLeft:
            if ((rule.rawWidth > 0 && rule.rawWidth != rawWidth) ||
                (rule.rawHeight > 0 && rule.rawHeight != rawHeight)) {
                continue;
            }
            resolved.rawWidth = rawWidth;
            resolved.rawHeight = rawHeight;
            resolved.width = rawWidth - rule.x;
            resolved.height = rawHeight - rule.y;
            break;
        case ActiveAreaRuleKind::RawBoundsWithMargins:
            if ((rule.rawWidth > 0 && rule.rawWidth != rawWidth) ||
                (rule.rawHeight > 0 && rule.rawHeight != rawHeight)) {
                continue;
            }
            resolved.rawWidth = rawWidth;
            resolved.rawHeight = rawHeight;
            resolved.width = rawWidth - rule.x - rule.rightTrim;
            resolved.height = rawHeight - rule.y - rule.bottomTrim;
            break;
        case ActiveAreaRuleKind::FixedEdgesWithRawConstraints:
            if ((rule.rawWidth > 0 && rule.rawWidth != rawWidth) ||
                (rule.rawHeight > 0 && rule.rawHeight != rawHeight)) {
                continue;
            }
            resolved.rawWidth = rawWidth;
            resolved.rawHeight = rawHeight;
            break;
        case ActiveAreaRuleKind::RawBottomWithFixedRight:
            if ((rule.rawWidth > 0 && rule.rawWidth != rawWidth) ||
                (rule.rawHeight > 0 && rule.rawHeight != rawHeight)) {
                continue;
            }
            resolved.rawWidth = rawWidth;
            resolved.rawHeight = rawHeight;
            resolved.height = rawHeight - rule.y - rule.bottomTrim;
            break;
        }
        if (resolved.x < 0 || resolved.y < 0 || resolved.width <= 0 ||
            resolved.height <= 0 || resolved.x + resolved.width > rawWidth ||
            resolved.y + resolved.height > rawHeight) {
            return std::nullopt;
        }
        return resolved;
    }
    return std::nullopt;
}

const CameraCropOverride* find_camera_crop_override(
    const std::string& make,
    const std::string& model)
{
    for (const CropEntry& entry : kCropEntries) {
        if (make == entry.make && model == entry.model) return &entry.crop;
    }
    return nullptr;
}

namespace {
#include "generated/pro_default_crop.inc"
}  // namespace

const CameraModeCrop* find_camera_mode_crop(
    const std::string& make,
    const std::string& model,
    int activeWidth,
    int activeHeight)
{
    const std::string combined = make.empty() ? model : make + " " + model;
    for (const CameraModeCrop& entry : kCameraModeCrops) {
        if (entry.activeWidth == activeWidth &&
            entry.activeHeight == activeHeight &&
            camera_identity_equal(combined, entry.camera)) {
            return &entry;
        }
    }
    return nullptr;
}


const CameraModeCrop* find_camera_mode_crop_nearest(
    const std::string& make,
    const std::string& model,
    int activeWidth,
    int activeHeight,
    int tolerance)
{
    const std::string combined = make.empty() ? model : make + " " + model;
    const CameraModeCrop* best = nullptr;
    int bestDistance = 0;
    for (const CameraModeCrop& entry : kCameraModeCrops) {
        const int dw = std::abs(entry.activeWidth - activeWidth);
        const int dh = std::abs(entry.activeHeight - activeHeight);
        if (dw > tolerance || dh > tolerance) continue;
        if (entry.width > activeWidth || entry.height > activeHeight) continue;
        if (!camera_identity_equal(combined, entry.camera)) continue;
        const int distance = dw + dh;
        if (best == nullptr || distance < bestDistance) {
            best = &entry;
            bestDistance = distance;
        }
    }
    return best;
}

const CanonCameraCalibrationReference* find_canon_camera_calibration_reference(
    const std::string& make,
    const std::string& model)
{
    const std::string combined = make.empty() ? model : make + " " + model;
    for (const auto& entry : kCanonCameraCalibrationReferences) {
        if (ascii_equal_insensitive(entry.canonicalCamera, model) ||
            ascii_equal_insensitive(entry.canonicalCamera, combined)) {
            return &entry;
        }
    }
    return nullptr;
}

const NikonModernModelReference* find_nikon_modern_model_reference(
    const std::string& make,
    const std::string& model)
{
    const std::string combined = make.empty() ? model : make + " " + model;
    for (const auto& entry : kNikonModernModelReferences) {
        // Both strings must be tried. `canonicalCamera` is the spaced form
        // used in reports and reference tables; `exifModelString` is the
        // literal the engine compares against .., which for ,
        // and is the underscore form the body actually writes
        // into EXIF (`NIKON Z5_2`, `NIKON Z6_3`, `Nikon Z50_2`). Identity
        // normalisation collapses separators but never inserts them, so
        // `Z50_2` cannot reach `Nikon Z 50 2` through canonicalCamera alone.
        if (camera_identity_equal(entry.canonicalCamera, model) ||
            camera_identity_equal(entry.canonicalCamera, combined) ||
            camera_identity_equal(entry.exifModelString, model) ||
            camera_identity_equal(entry.exifModelString, combined)) {
            return &entry;
        }
    }
    return nullptr;
}

bool nikon_embedded_geometry_supported(
    const NikonModernModelReference* reference)
{
    // No resolved internal model id means the dispatch has no arm for this
    // body, which is the same outcome as an id that misses every range test:
    // the builder returns without composing a single plane.
    if (reference == nullptr) return false;
    const int id = reference->internalModelId;
    if (id >= kNikonEmbeddedGeometryCompactLowBegin &&
        id <= kNikonEmbeddedGeometryCompactLowEnd) {
        return true;
    }
    return id >= kNikonEmbeddedGeometryMainBegin &&
           id <= kNikonEmbeddedGeometryMainEnd;
}

bool nikon_modern_base_distortion_enabled(
    const NikonModernModelReference* reference,
    std::uint8_t distortionCorrection)
{
    // The tag parser only accepts method 1..3, so anything else never reached
    // a config block at all.
    if (distortionCorrection < 1u || distortionCorrection > 3u) return false;
    // Bodies the builder does not service never reach the config block, so
    // there is no base plane to gate. Callers are expected to drop the whole
    // stage in that case; returning false keeps the two predicates consistent
    // if only this one is consulted.
    if (!nikon_embedded_geometry_supported(reference)) return false;
    const int index = reference->internalModelId - kNikonModernModelIdBegin;
    if (index < 0 || index > 14) return true;
    const bool inRoutingMask =
        ((kNikonModernRoutingMask >> static_cast<unsigned>(index)) & 1u) != 0u;
    const bool methodTakesMaskBranch =
        distortionCorrection == 1u || distortionCorrection == 2u;
    return !(inRoutingMask && methodTakesMaskBranch);
}

bool nikon_modern_embedded_vignette_enabled(
    const NikonModernModelReference* reference,
    std::uint8_t distortionCorrection)
{
    // Same fall-through as the geometry planes: an unserviced body never
    // reaches either arm, so the producer is never called and there is no
    // embedded vignette to apply.
    if (!nikon_embedded_geometry_supported(reference)) return false;
    const int index = reference->internalModelId - kNikonModernModelIdBegin;
    // Ids past the mask's width miss the `ls` guard on the shift and take the
    // escape, which is the arm that hands the vignette to the pipeline.
    if (index < 0 || index > 14) return true;
    const bool inRoutingMask =
        ((kNikonModernRoutingMask >> static_cast<unsigned>(index)) & 1u) != 0u;
    // Note the absence of a method 1..3 precondition here: unlike the base
    // distortion plane, method 0 is a pass, not a reject. See the header.
    const bool methodTakesMaskBranch =
        distortionCorrection == 1u || distortionCorrection == 2u;
    // The third term of the dispatch is a version lower bound that treats an
    // unset value as passing (`v == 0 || v >= 0x0c040000`). We do not carry the
    // field it reads yet, and its unset case is the passing one, so the gate is
    // modelled as taken. Left explicit so the missing term stays visible.
    const bool versionGateTaken = true;
    return !(versionGateTaken && inRoutingMask && methodTakesMaskBranch);
}

bool panasonic_embedded_distortion_is_always_on(const std::string& exifModel)
{
    for (const PanasonicDistortionModelReference& row :
             kPanasonicDistortionModels) {
        if (!ascii_equal_insensitive(row.exifModel, exifModel)) continue;
        const int index =
            row.internalModelId - kPanasonicDistortionModelIdBegin;
        if (index < 0 || index > kPanasonicDistortionModelIdSpan) break;
        const bool toggleable =
            ((kPanasonicDistortionToggleableMask >>
              static_cast<unsigned>(index)) &
             1ull) != 0ull;
        return !toggleable;
    }
    // No row, or an id the mask does not cover: the distortion goes straight
    // into the always-on stage.
    return true;
}

bool sony_embedded_distortion_model_accepted(const std::string& exifModel)
{
    for (const SonyEmbeddedDistortionModelReference& row :
             kSonyEmbeddedDistortionModels) {
        if (!ascii_equal_insensitive(row.exifModel, exifModel)) continue;
        for (const auto& range : kSonyEmbeddedDistortionRanges) {
            if (row.internalModelId >= range[0] &&
                row.internalModelId <= range[1]) {
                return true;
            }
        }
        return false;
    }
    // No row means no internal model id to test, which lands in the same place
    // as an id that misses every range: the distortion kind stays disabled and
    // the table is never sampled. The lateral-CA kinds are unaffected -- their
    // enable never consults the model.
    return false;
}

std::optional<DngCameraCalibration> derive_canon_camera_calibration(
    const std::string& make,
    const std::string& model,
    const std::array<std::uint32_t, 4>& daylightWbRgbg)
{
    const auto* reference =
        find_canon_camera_calibration_reference(make, model);
    if (reference == nullptr || daylightWbRgbg[0] == 0u ||
        daylightWbRgbg[1] == 0u || daylightWbRgbg[2] == 0u ||
        daylightWbRgbg[3] == 0u) {
        return std::nullopt;
    }

    const double redRatio = static_cast<double>(daylightWbRgbg[0]) /
                            static_cast<double>(daylightWbRgbg[1]);
    const double blueRatio = static_cast<double>(daylightWbRgbg[2]) /
                             static_cast<double>(daylightWbRgbg[3]);
    const double redCalibration = reference->daylightRatios[0] / redRatio;
    const double blueCalibration = reference->daylightRatios[1] / blueRatio;

    // The the engine branch rejects the complete matrix unless both calculated
    // channels lie in this interval.
    if (!std::isfinite(redCalibration) || !std::isfinite(blueCalibration) ||
        redCalibration < 0.8 || redCalibration > 1.25 ||
        blueCalibration < 0.8 || blueCalibration > 1.25) {
        return std::nullopt;
    }

    const DngCameraCalibration::Matrix matrix{
        {round_dng_camera_calibration(redCalibration), 0.0, 0.0, 0.0, 1.0, 0.0,
         0.0, 0.0, round_dng_camera_calibration(blueCalibration)}};
    DngCameraCalibration result;
    result.cameraCalibration1 = matrix;
    result.cameraCalibration2 = matrix;
    result.hasCameraCalibration1 = true;
    result.hasCameraCalibration2 = true;
    return result;
}

} // namespace pomraw
