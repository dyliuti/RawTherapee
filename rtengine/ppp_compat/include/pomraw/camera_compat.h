#pragma once

#include "pomraw/camera_calibration.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pomraw {

struct LinearizationWhiteSelectorEntry {
    int iso = 0;
    std::uint32_t white = 0;
};

struct LinearizationWhiteIsoRangeEntry {
    int minimumIso = 0;
    int maximumIso = 0;
    std::uint32_t white = 0;
};

struct LinearizationWhiteBitDepthEntry {
    int rawBitDepth = 0;
    std::uint32_t white = 0;
};

enum class LinearizationWhiteRuleKind {
    Fixed,
    RawBitDepthMaximum,
    ScaledRawBitDepthMaximum,
    RawBitDepthMapWithDefault,
    RawWidthThresholdWithBitDepthFallback,
    MinimumOfColorDataWhiteAndCap,
    ExactIsoLookup,
    IsoMapWithDefault,
    IsoThreshold,
    ImageMaximumWithMinimum,
    // Sony ARW builder: the white level depends on the sony_raw_file_type and
    // whether the model ID is in the post-decoder-white set. For post-decoder
    // models with ftype 0/1/2/3/5, white = Floor(DNG WhiteLevel ) with
    // absent-tag default 2^BitsPerSample - 1. For non-post-decoder models with
    // ftype 0/2, white = model scalar. ftype 4 always yields 4095; ftype 6
    // always yields 32800.
    SonyArwPriorityTree,
};

// the engine's Canon builders read one field, metadata+, but its single producer
// (store ) picks the ColorData byte offset per internal model ID
// through a three-level dispatch. Ten of the eleven reachable offsets land on
// ExifTool SpecularWhiteLevel; only ColorData7 version 11 (750D/760D) lands on
// NormalWhiteLevel. The rule therefore has to name its own input.
enum class ColorDataWhiteSource {
    NotUsed,
    SpecularWhiteLevel,
    NormalWhiteLevel,
};

// the engine stores the Canon HTP selector as a boolean, but two MakerNote producers
// use different predicates. Keep the producer predicate in the rule instead
// of treating the source integer as a generic RAW-mode flag.
enum class HighlightTonePriorityPredicate {
    NotUsed,
    SourceIsNonZero,
    SourceEqualsOne,
    UnreachableProducer,
};

struct LinearizationWhiteRule {
    std::string formatFamily;
    std::string mode;
    LinearizationWhiteRuleKind kind = LinearizationWhiteRuleKind::Fixed;
    HighlightTonePriorityPredicate highlightTonePriorityPredicate =
        HighlightTonePriorityPredicate::NotUsed;
    bool shiftIsoByHighlightTonePriority = false;
    // Which ColorData white the model's metadata+ producer supplies.
    ColorDataWhiteSource colorDataWhiteSource = ColorDataWhiteSource::NotUsed;

    // Operation operands. Unused fields remain zero/nullopt.
    std::uint32_t value = 0;
    std::uint32_t alternateValue = 0;
    int maximumIso = 0;
    std::optional<std::uint32_t> defaultWhite;
    bool defaultWhiteIsRawBitDepthMaximum = false;
    std::vector<LinearizationWhiteSelectorEntry> table;
    std::vector<LinearizationWhiteBitDepthEntry> bitDepthTable;
    std::optional<std::uint32_t> bitDepthDefaultWhite;
    int maximumRawWidth = 0;
    int imageBottomTrim = 0;
    std::uint32_t scaleNumerator = 0;
    std::uint32_t scaleDenominator = 0;
    std::string evidence;
    // Sony ARW priority tree operands. modelScalarWhite is the per-model ftype
    // 0/2 scalar (///). isPostDecoderWhite selects
    // whether the rule uses Floor(DNG WhiteLevel) or the model scalar.
    std::uint32_t modelScalarWhite = 0;
    bool isPostDecoderWhite = false;
};

struct LinearizationWhiteInputs {
    std::string formatFamily;
    std::string mode;
    int iso = 0;
    int rawBitDepth = 0;
    int rawWidth = 0;
    int rawHeight = 0;
    // The two ExifTool-named ColorData white levels. A rule consumes exactly
    // the one its colorDataWhiteSource names; supplying only the other one
    // fails closed rather than substituting.
    std::optional<std::uint32_t> colorDataSpecularWhiteLevel;
    std::optional<std::uint32_t> colorDataNormalWhiteLevel;
    int canonHighlightTonePriority = 0;
    std::optional<std::uint32_t> imageMaximum;
    // Sony ARW inputs: DNG WhiteLevel tag (first component, type 3 or
    // 4, from the SubIFD) and Sony SubIFD tag (SonyRawFileType, type 3,
    // count 1). Both are read from the file's TIFF structure.
    std::optional<std::uint32_t> dngWhiteLevel;
    std::optional<int> sonyRawFileType;
};

struct BaselineExposureIsoDeltaEntry {
    int iso = 0;
    float deltaEv = 0.f;
};

enum class BaselineExposureRuleKind {
    NoAdjustment,
    ExactIsoDelta,
    IsoAboveDelta,
    IsoAtMostDelta,
    MetadataUint16Log2Delta,
    // Canon's ordinary full-resolution builder arms call the mutator
    // , which computes log2((actualWhite - blk) / (referenceWhite -
    // blk)) from the four per-channel black levels and also rewrites
    // ShadowScale. The reference white is the arm's own immediate and must
    // never be shared between models.
    CanonWhiteRatioLog2,
    // Same mutator, reached through the wrapper , which looks both
    // whites up in one ISO-keyed table (reference ISO and actual ISO).
    CanonIsoTableWhiteRatioLog2,
    // An ISO ladder whose arms select between no adjustment, a static EV
    // delta with an optional ShadowScale rational, and a white ratio.
    CanonIsoPiecewise,
    // The Olympus ORF builder overwrites BaselineExposure outright rather than
    // adjusting it: the value is `constant + log2(identity / calibration)`,
    // where `calibration` is the second word of Olympus ImageProcessing
    // (MakerNote 0x2040) tag 0x0805 SensorCalibration and `identity` is the
    // arm's own denominator. A zero calibration word gates the write off, so
    // the adapter's value survives. Because the write is absolute, the rule
    // reports `value - baselineExposureEv` and depends on the caller having
    // filled that input -- the same contract the CR3 second stage relies on.
    // `deltaEv` carries the additive constant, `metadataTag` the 0x0805 tag and
    // `identityValue` the denominator.
    OlympusSensorCalibrationLog2,
};

// Which white an arm hands the mutator. `Constant` is the arm's immediate;
// `ColorDataWhiteWithCap` is min(ColorDataWhite, cap) with the ColorData field
// named per model by the metadata+ producer.
enum class BaselineExposureWhiteSource {
    Constant,
    ColorDataWhiteWithCap,
};

struct BaselineExposureWhiteOperand {
    BaselineExposureWhiteSource source = BaselineExposureWhiteSource::Constant;
    std::uint32_t value = 0;
    std::uint32_t cap = 0;
    ColorDataWhiteSource colorDataWhiteSource = ColorDataWhiteSource::NotUsed;
};

struct BaselineExposureIsoWhiteEntry {
    int iso = 0;
    std::uint32_t white = 0;
};

enum class BaselineExposureBodyKind {
    None,
    WhiteRatio,
    IsoTableWhiteRatio,
    IsoDelta,
};

// One resolved arm body. A ladder interval carries the same shape as a
// top-level body so the two share one evaluator.
struct BaselineExposureBody {
    BaselineExposureBodyKind kind = BaselineExposureBodyKind::None;
    std::uint32_t referenceWhite = 0;
    BaselineExposureWhiteOperand actualWhite;
    int referenceIso = 0;
    std::vector<BaselineExposureIsoWhiteEntry> isoWhiteTable;
    float deltaEv = 0.f;
    // Static ShadowScale rational the arm stores through the gate.
    // Only rationals the gate accepts (0 < value <= 1) are carried.
    bool hasShadowScale = false;
    std::uint32_t shadowScaleNumerator = 0;
    std::uint32_t shadowScaleDenominator = 0;
};

struct BaselineExposureIsoInterval {
    int isoFrom = 0;
    bool hasIsoThrough = false;
    int isoThrough = 0;
    BaselineExposureBody body;
};

struct BaselineExposureInputs {
    std::string formatFamily;
    std::string mode;
    int iso = 0;
    std::optional<std::uint16_t> sonyTag7316;
    // Olympus ImageProcessing (MakerNote 0x2040) tag 0x0805 SensorCalibration,
    // second word. The ORF builder reads it as an unsigned 32-bit word and
    // treats zero as "leave BaselineExposure alone", so an absent tag is not
    // the same as a zero one: missing fails the rule closed.
    std::optional<std::uint32_t> olympusSensorCalibration1;
    // Canon mutator inputs. The four per-channel black levels are averaged in
    // double exactly as 's caller does; missing blacks fail closed
    // rather than standing in as zero.
    bool hasCanonChannelBlacks = false;
    std::array<double, 4> canonChannelBlacks{{0.0, 0.0, 0.0, 0.0}};
    std::optional<std::uint32_t> colorDataSpecularWhiteLevel;
    std::optional<std::uint32_t> colorDataNormalWhiteLevel;
    int canonHighlightTonePriority = 0;
    // ShadowScale as it stands when the builder arm runs. the engine reads
    // negative+ through the unsigned-rational getter; the DNG default is
    // 1.0, which selects the mutator's exact-1.0 fast path.
    double shadowScale = 1.0;
    // BaselineExposure as it stands when the builder arm runs, already
    // including the HighlightTonePriority term. A two-stage rule needs it
    // because the intermediate value is stored as a 1/100 rational between the
    // two dispatches, so stage 2 adds to a quantized absolute EV rather than to
    // a running delta.
    float baselineExposureEv = 0.f;
};

// What one builder arm did. the engine's mutator writes BaselineExposure *and*
// ShadowScale, so a caller that only reads the EV delta would silently drop
// half of the arm's effect.
struct BaselineExposureOutcome {
    float deltaEv = 0.f;
    bool hasShadowScale = false;
    double shadowScale = 1.0;
};

// A format builder can adjust the fBaselineExposure value previously written
// by the proprietary-negative adapter. These rules represent only branches
// whose complete predicates are available through the decoder API. Rules that
// still depend on private builder fields remain in the JSON evidence but are
// deliberately omitted from the executable registry.
struct BaselineExposureRule {
    std::string formatFamily;
    std::string mode;
    BaselineExposureRuleKind kind = BaselineExposureRuleKind::NoAdjustment;
    std::vector<BaselineExposureIsoDeltaEntry> isoDeltas;
    int thresholdIso = 0;
    float deltaEv = 0.f;
    std::uint16_t metadataTag = 0;
    std::uint16_t minimumValue = 0;
    std::uint16_t maximumValue = 0;
    std::uint16_t identityValue = 0;
    std::string evidence;
    // Canon-only operands. `body` carries the arm's single resolved rule;
    // `isoIntervals` is non-empty only for CanonIsoPiecewise, in which case
    // `body.kind` is unused. The HTP predicate right-shifts the selector ISO
    // exactly as the linearization-white rules do.
    BaselineExposureBody body;
    std::vector<BaselineExposureIsoInterval> isoIntervals;
    HighlightTonePriorityPredicate highlightTonePriorityPredicate =
        HighlightTonePriorityPredicate::NotUsed;
    bool shiftIsoByHighlightTonePriority = false;
    // The CR3 builder runs two independent per-model dispatches in sequence --
    // an ISO ladder then a white mutator -- and stores BaselineExposure as a
    // 1/100 rational in between, so the two deltas cannot be summed into one.
    // `secondStageBody` is that tail; it never branches on the ISO, which is
    // why it is a bare body rather than a second interval list.
    bool hasSecondStage = false;
    BaselineExposureBody secondStageBody;
    // The human-readable form of *this* rule. A Canon camera carries a CR2 and
    // a CR3 rule whose arithmetic differs, so the diagnostic string has to
    // travel with the rule rather than with the camera; the config-level
    // `baselineExposureAdjustmentExpression` describes only the first one.
    std::string expression;
};

enum class ActiveAreaRuleKind {
    Fixed,
    RawBoundsWithFixedTopLeft,
    RawBoundsWithMargins,
    FixedEdgesWithRawConstraints,
    RawBottomWithFixedRight,
};

struct ActiveAreaRule {
    std::string formatFamily;
    std::string mode;
    ActiveAreaRuleKind kind = ActiveAreaRuleKind::Fixed;
    int rawWidth = 0;
    int rawHeight = 0;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int minimumRawWidth = 0;
    int minimumRawHeight = 0;
    int excludedRawWidth = 0;
    int rightTrim = 0;
    int bottomTrim = 0;
};

struct CanonCameraCalibrationReference {
    std::string canonicalCamera;
    int internalModelId = -1;
    // Model reference WB ratios R/G and B/G from the frozen calibration.
    std::array<double, 2> daylightRatios{{1.0, 1.0}};
    std::string evidence;
    // The engine reads the ColorData WB entry at short 5 * w19 + 63. w19 is 13
    // on the older bodies (short 128, the Daylight entry) and 15 on the newer
    // ColorData layouts (short 138, which LibRaw names Shade).
    bool referenceIsShadeEntry = false;
};

// the engine's internal model id, i.e. the value the geometry builders read from
// metadata+. Only the Nikon Z-mount range is populated,
// because that is the range whose dispatch has been defined instruction by
// instruction. Anything outside it stays absent rather than guessing an id.
struct NikonModernModelReference {
    std::string canonicalCamera;
    // The byte-exact string the engine's dispatch compares the EXIF Model
    // against. It is not always the spaced canonical form: the engine uses `Z6_3`,
    // `Z50_2` and `Z5_2` for three bodies, and those underscore forms are what
    // the cameras actually write into EXIF. Matching only `canonicalCamera`
    // silently misses them, because identity normalisation collapses
    // separators but never inserts them.
    std::string exifModelString;
    int internalModelId = -1;
    std::string evidence;
};

const NikonModernModelReference* find_nikon_modern_model_reference(
    const std::string& make,
    const std::string& model);

// Entry gate for the whole Nikon embedded-profile geometry stage.
//
// The builder opens by dispatching on the internal model id and services only
// four id groups:
//   0x139..0x13a   two fixed-lens compacts
//   0x183..0x191   the fifteen Z-mount bodies
//   0x192..0x194   three later fixed-lens compacts
//   0x195          one more compact, behind an additional own flag
// Every other id -- i.e. every F-mount DSLR -- falls through the two range
// tests and the final `cmp #0x195` straight to the function epilogue, so for
// those bodies nothing at all is built from the embedded block: no base
// distortion, no lateral-CA planes, and no embedded vignette either (the
// vignette producer is called from inside this builder, from its two serviced
// arms only, so it is unreachable once the dispatch has fallen through).
//
// A body whose internal model id does not resolve takes the same
// fall-through: the id must be named by the dispatch to be serviced, and
// absence of a row is absence of evidence that it is. `find_nikon_modern_...`
// currently resolves the Z-mount range only, so the compact ids above are
// gated by the same conservative default until their EXIF Model literals are
// recovered too.
bool nikon_embedded_geometry_supported(
    const NikonModernModelReference* reference);

// Routing predicate for the base-distortion plane, evaluated only for bodies
// that pass `nikon_embedded_geometry_supported`.
// Base distortion is dropped when the model bit is set in the mask AND
// the tag-5 method byte is 1 or 2; every other in-range combination reaches
// the config block that reads the tag-5 accepted flag.
bool nikon_modern_base_distortion_enabled(
    const NikonModernModelReference* reference,
    std::uint8_t distortionCorrection);

// Routing predicate for the embedded vignette (tag 6), evaluated only for
// bodies that pass `nikon_embedded_geometry_supported`.
//
// The vignette producer sits on one arm of the same dispatch, and that arm is
// reached only when three things hold at once: the version gate passes, the
// model bit is set in the routing mask, and the tag-5 method byte is 1 or 2.
// Reaching it means the *builder* runs and the embedded vignette is consumed
// there instead of being handed to the render pipeline, so from our side the
// observable is inverted: that combination is exactly when no embedded
// vignette is applied to the image.
//
// This differs from `nikon_modern_base_distortion_enabled` in one case only.
// A method byte outside 1..2 — including the 0 that a missing or rejected
// tag 5 leaves behind — fails the method test, escapes to the other arm, and
// still applies the vignette; base distortion has no plane to build there and
// stays off. Do not merge the two predicates on the strength of how similar
// they look.
bool nikon_modern_embedded_vignette_enabled(
    const NikonModernModelReference* reference,
    std::uint8_t distortionCorrection);

// Routing predicate for the Panasonic RW2 embedded distortion (IFD0 tag
// 0x0119). After the tag gate passes, the reference implementation consults a
// per-model whitelist on the internal model id: a whitelisted body gets an
// identity polynomial in the always-on radial stage and the real distortion is
// parked in a user-toggleable built-in lens profile that a default render
// leaves off, while every other body gets the real distortion in the always-on
// stage. So this returns true exactly for the bodies NOT on that list.
//
// The list covers 16 ids -- DC-G9M2, DC-G97/G99M2, DC-G100/G110/G100D,
// DC-GH5M2, DC-GH6, DC-GH7, DC-FZ80D/FZ82D/FZ85D,
// DC-ZS80D/TZ95D/TZ96D/TZ99/ZS99, DC-S1M2, DC-S1M2ES, DC-S1RM2, DC-S5/S5D,
// DC-S5M2, DC-S5M2X, DC-S9, DC-L10 -- and is carried as the EXIF Model
// literals the reference model dispatch itself compares against, because no
// internal model id is plumbed for RW2 on this side. Bodies with no row take
// the always-on branch, which is also what a clear mask bit does.
bool panasonic_embedded_distortion_is_always_on(const std::string& exifModel);

// Routing predicate for the Sony ARW embedded radial distortion (SubIFD tag
// 0x7037). The provider that owns the sample arrays sets its per-kind enable
// bytes from two different tests: the distortion kind is enabled only when the
// internal model id falls in one of three narrow ranges, while the lateral-CA
// kinds are enabled by the stored sample count alone, with no model involved.
// A body that misses the ranges never reaches the distortion sample consumer,
// so its 0x7037 table contributes nothing to a default render even when the
// 0x7036 gate byte says the camera itself corrected the frame.
//
// The accepted ids are 0x2a3..0x2a4, 0x2e8..0x2e9 and 0x2ee..0x2fd -- 20 ids,
// carried as ranges rather than as the names they happen to enumerate, because
// ranges are what the dispatch tests. They resolve to the fixed-lens compacts:
// DSC-HX95, DSC-HX99, DSC-RX0, DSC-RX0M2, DSC-RX10 through RX10M4, DSC-RX100
// through RX100M7A, and the fixed-lens ZV-1 bodies. Every interchangeable-lens
// body sits outside them, including the ZV-E1/ZV-E10/ZV-E10M2 ids immediately
// after the top of the last range.
//
// Applying the table without this gate is not a small error: it moves 22 corpus
// frames from roughly 1-3 MAE to 11-36, while the two fixed-lens frames that do
// pass it improve from 24.09 to 2.94 and 13.09 to 1.40.
bool sony_embedded_distortion_model_accepted(const std::string& exifModel);

// Camera-specific values defined for interoperability with one frozen
// reference build. Keep this separate from RawSpeed/LibRaw sensor metadata and DCP
// colour profiles: those databases have different provenance and lifecycles.
struct CameraConfig {
    std::string canonicalCamera;
    std::string version;
    // Evidence and value for the proprietary-RAW adapter's
    // dng_negative::fBaselineExposure. Unknown remains nullopt.
    std::string evidence;
    std::optional<float> defaultExposureEv;
    // Adjacent public DNG SDK fields defined from the same proprietary RAW
    // adapter path. They are metadata for noise/sharpening stages, not colour
    // or exposure gains. Unknown remains nullopt.
    // Keep this as binary64: the engine's cr_mosaic_info producer computes the
    // effective core3 input before narrowing it to the stage's float field.
    std::optional<double> baselineNoise;
    std::optional<float> baselineSharpness;

    // Proprietary adapters set dng_mosaic_info::fBayerGreenSplit through
    // dng_negative::SetBayerGreenSplit. Missing means that the selected arm
    // has not been proved, not that the engine uses zero.
    std::string bayerGreenSplitStatus;
    std::string bayerGreenSplitEvidence;
    std::optional<std::uint32_t> bayerGreenSplit;

    // Post-adapter format-builder adjustment to fBaselineExposure. This is
    // additive and executes after defaultExposureEv has initialized the same
    // DNG SDK field.
    std::string baselineExposureAdjustmentStatus;
    std::string baselineExposureAdjustmentExpression;
    std::string baselineExposureAdjustmentEvidence;
    std::vector<BaselineExposureRule> baselineExposureRules;

    // Camera adapter RAW limit. This is a different layer from the
    // dng_linearization_info WhiteLevel used to construct uint16 Stage2.
    std::string rawLimitStatus;
    std::string rawLimitExpression;
    std::string rawLimitEvidence;
    std::optional<std::uint32_t> rawLimit;

    // Actual dng_linearization_info WhiteLevel. Some adapters select it from
    // an exact ISO-keyed table rather than storing one camera-wide scalar.
    std::string linearizationWhiteStatus;
    std::string linearizationWhiteExpression;
    std::string linearizationWhiteEvidence;
    std::optional<std::uint32_t> linearizationWhite;
    std::vector<LinearizationWhiteSelectorEntry> linearizationWhiteByIso;
    std::vector<LinearizationWhiteIsoRangeEntry> linearizationWhiteByIsoRange;
    std::vector<LinearizationWhiteBitDepthEntry> linearizationWhiteByBitDepth;
    std::optional<std::uint32_t> linearizationWhiteBitDepthFallback;
    // Scoped executable rules defined from the format builder. These take
    // precedence over the legacy scalar/table fields above.
    std::vector<LinearizationWhiteRule> linearizationWhiteRules;

    // Model- and full-RAW-dimension-qualified Stage2 processing rectangle.
    // It is distinct from the decoder's default output crop.
    std::string activeAreaStatus;
    std::string activeAreaEvidence;
    std::vector<ActiveAreaRule> activeAreas;

    // Every advertised camera has a registry row even when a field is not
    // yet defined. maxSplit is nullopt for predicate-dependent records.
    std::size_t registryRecordIndex = 0;
    std::string configurationStatus;
    std::string maxSplitStatus;
    std::string maxSplitEvidence;
    std::optional<float> maxSplit;

    // The reference converter's own camera key: it matches the EXIF Model field
    // against `exifModelStrings` (case-insensitive, whole string) to obtain one
    // of `internalModelIds`, and only the record that id selects publishes
    // `canonicalCamera`. The display name is therefore a *result* of the lookup,
    // never its key -- bodies that share a record publish no name of their own,
    // and bodies whose EXIF spelling differs from the display name (`NIKON
    // Z6_3`, `GFX100S II`, `FinePix X100`) cannot be reached from the name at
    // all, because identity normalisation can collapse a separator but never
    // insert one. Matching these spellings first is not a compatibility shim; it
    // is the lookup being reproduced.
    std::string modelIdDispatchStatus;
    std::vector<std::uint32_t> internalModelIds;
    std::vector<std::string> exifModelStrings;
    std::string modelIdDispatchEvidence;
};

// Evidence-backed model-level configuration is useful for reproducing a
// frozen reference build, but it is not a decoder capability claim. Mode-specific
// RAW support still comes from the runtime RawSpeed/LibRaw probe.

struct CameraCropOverride {
    int width;
    int height;
    std::string evidence;
    std::optional<int> x;
    std::optional<int> y;
};

// Default crop calibrated per (camera, active-area size). Entries come from
// the reference converter's DefaultCropOrigin/DefaultCropSize measured on the
// corpus samples, so in-camera crop modes (FX/1.2x/DX, ...) resolve to
// distinct rows via their distinct active-area dimensions. Offsets are
// relative to the active-area origin reported by the decoder.
struct CameraModeCrop {
    const char* camera;  // "<make> <model>" engine identity
    int activeWidth;     // reference active-area dimensions (primary key)
    int activeHeight;
    int offsetX;         // crop origin relative to the active-area origin
    int offsetY;
    // The reference converter's own raw frame for these samples, and the crop
    // origin expressed inside it. When the local decoder resolves a different
    // active-area size the offsets above cannot be anchored, but the reference
    // raw frame shares its origin with the decoder's raw buffer, so absX/absY
    // still locate the window. rawWidth/rawHeight are 0 when samples of one
    // key disagree on the stored frame, which makes the absolute anchor
    // unusable.
    int rawWidth;
    int rawHeight;
    int absX;
    int absY;
    int width;
    int height;
};

const CameraConfig* find_camera_config(
    const std::string& make,
    const std::string& model);

// The reference resolution order. `exifModel` is the EXIF Model field verbatim
// (see read_raw_exif_model); when it matches one of a record's recovered
// spellings that record wins outright, and only when it matches nothing does the
// display-name match above run as a fallback. Passing an empty `exifModel` is
// equivalent to the two-argument form.
const CameraConfig* find_camera_config(
    const std::string& make,
    const std::string& model,
    const std::string& exifModel);

std::size_t camera_registry_size();
const CameraConfig* camera_config_at(std::size_t index);

std::optional<std::uint32_t> resolve_linearization_white(
    const CameraConfig& config,
    int iso,
    int rawBitDepth = 0);

const BaselineExposureRule* find_baseline_exposure_rule(
    const CameraConfig& config,
    const std::string& formatFamily,
    const std::string& mode);

std::optional<float> resolve_baseline_exposure_adjustment(
    const CameraConfig& config,
    const std::string& formatFamily,
    const std::string& mode,
    int iso);

std::optional<float> resolve_baseline_exposure_adjustment(
    const CameraConfig& config,
    const BaselineExposureInputs& inputs);

// The full arm result, including the ShadowScale the Canon mutator rewrites.
// Returns nullopt when no rule matches the family/mode or when a matched rule's
// inputs are unavailable — never a substituted zero.
std::optional<BaselineExposureOutcome> resolve_baseline_exposure_outcome(
    const CameraConfig& config,
    const BaselineExposureInputs& inputs);

float quantize_baseline_exposure(float exposureEv);

// The Canon HighlightTonePriority baseline term. It is not a per-model arm: the
// same body is reached from every Canon model arm of both the CR2 and the CR3
// builder, and it computes
//
//   ev = HighlightTonePriority ? 1.0 : 0.0
//   BaselineExposure = quantize100(BaselineExposure + ev)
//   ShadowScale = exp2(-ev), stored only through the 0 < v <= 1 gate
//
// *before* the per-model BaselineExposure arm, so the arm's mutator sees the
// already-raised field and the 0.5 ShadowScale. The term models the camera
// exposing one stop below its reported ISO when HighlightTonePriority is on.
struct CanonHighlightTonePriorityTerm {
    bool applies = false;
    float deltaEv = 0.f;
    double shadowScale = 1.0;
};

CanonHighlightTonePriorityTerm resolve_canon_highlight_tone_priority_term(
    int highlightTonePriority);

const LinearizationWhiteRule* find_linearization_white_rule(
    const CameraConfig& config,
    const std::string& formatFamily,
    const std::string& mode);

std::optional<std::uint32_t> resolve_linearization_white(
    const CameraConfig& config,
    const LinearizationWhiteInputs& inputs);

std::optional<ActiveAreaRule> resolve_active_area(
    const CameraConfig& config,
    const std::string& formatFamily,
    const std::string& mode,
    int rawWidth,
    int rawHeight);

const CameraCropOverride* find_camera_crop_override(
    const std::string& make,
    const std::string& model);

// Looks up the calibrated default crop for the camera and the active-area
// dimensions of the current frame. Returns nullptr when no calibrated row
// exists (callers keep the metadata/decoder-derived crop in that case).
const CameraModeCrop* find_camera_mode_crop(
    const std::string& make,
    const std::string& model,
    int activeWidth,
    int activeHeight);

// Fallback lookup keyed by the stored raw frame dimensions, for decoders
// whose active-area window differs from the reference (use absoluteX/Y).
const CameraModeCrop* find_camera_mode_crop_nearest(
    const std::string& make,
    const std::string& model,
    int activeWidth,
    int activeHeight,
    int tolerance);

const CanonCameraCalibrationReference* find_canon_camera_calibration_reference(
    const std::string& make,
    const std::string& model);

std::optional<DngCameraCalibration> derive_canon_camera_calibration(
    const std::string& make,
    const std::string& model,
    const std::array<std::uint32_t, 4>& daylightWbRgbg);

} // namespace pomraw
