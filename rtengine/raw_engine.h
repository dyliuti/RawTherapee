#ifndef __RAW_ENGINE_H
#define __RAW_ENGINE_H

#include "rawengine_types.h"

#ifdef __cplusplus
extern "C"
{
#endif

// 当前导出 API 版本，与 RTE_API_VERSION 一致。
int RAWENGINE_API rte_api_version(void);
#if defined(_WIN32) && defined(RAWENGINE_STATIC)
void rte_set_omp_log_callback(void (*callback)(const char*));
#endif

// Session ABI capability. Existing libraries may not export this symbol;
// optional consumers must resolve it before enabling the Session path.
int RAWENGINE_API rte_raw_session_api_version(void);

// 引擎初始化。options 为 NULL 或 resource_path 为 NULL/空时，
// 按模块所在目录自动推断资源路径（profiles、ICC/DCP 数据、JSON 数据库）。
int RAWENGINE_API rte_engine_init(const rte_engine_options* options);

// 解码 RAW 文件，输出 8bit RGBA。
// options 为 NULL 时等价于 { scale=RTE_SCALE_FULL, lens=NULL }。
// 成功返回 0（错误码见 raw_engine_error_def.h），out 需用 rte_image_buffer_free 释放。
int RAWENGINE_API rte_decode(const char* filename,
                             const rte_decode_options* options,
                             rte_image_buffer* out);

// Session V1: same rules/lens/demosaic/force_raw as decode, FULL/4K/3K/2K.
// Invalid scales and non-ProPhoto working profiles are rejected
// (no silent fallback). Retains the complete post-stage_transform image, including
// geometry/base operations. Linear ProPhoto is native RT float encoding, nominal
// 0..65535 (not 0..1); negative/over-white values are not clipped.
// NR options are NOT connected; the default color_amount=25 does not enable NR.
// Returns 0 on success, -1 invalid arguments, -2 failure/unsupported pipeline.
int RAWENGINE_API rte_raw_session_open(const char* filename,
                                      const rte_decode_options* options,
                                      rte_raw_session** out);

// Session ABI V2 additive clean/source mode; same arguments, validation and
// ownership as V1 open. Uses the SAME get_linear/finish/close functions below.
// Retains after stage_to_working_space, before stage_working_base_operations;
// each finish runs base operations (including geometry) on a fresh source copy.
// Source view dimensions are pre-geometry and may differ from finish output.
// Explicitly disables legacy dirpyrDenoise/RGB NR, NOT every noise-related tool.
// WB, configured raw preprocessing/capture sharpening/Retinex/spot removal,
// film-negative and input profile conversion (including enabled DCP processing)
// have already run. This is NOT untouched demosaic or pre-DCP-nonlinear data.
// FULL no-edit decode parity is only expected with legacy NR off, not for all rules.
// Noise evidence is queried separately in ABI V3, never implied by this view.
// V4 previews reorder toWorking -> early resize -> retain -> baseops -> finish.
// A crop (including the EXIF fallback crop promoted to a regular crop) is
// applied to the retained plane itself: preview crops then FitBox-scales
// (appliesTo "Cropped area"), FULL crops at native coordinates. The retained
// linear view, finish output and render-at-white geometry are therefore the
// cropped frame and share one aspect across all scales.
// Preview returns -2 (out cleared) for upscaling,
// or needsTransform geometry/spatial effects (including lens correction), framing,
// locallab, or a crop that collapses/exceeds the canvas. No fallback to V1.
// EXIF/coarse orientation is applied before retention and remains supported.
// FULL and V1 retain their existing geometry/fallback behavior.
// This reordered clean pipeline does NOT guarantee legacy scaled byte parity.
int RAWENGINE_API rte_raw_source_session_open(const char* filename,
                                             const rte_decode_options* options,
                                             rte_raw_session** out);

// V6 metadata-only query: no InitialImage, unpack, demosaic or session creation.
// Init must precede the call. Options/lens validation matches source-session open;
// scale is validated but dimensions are always native, even for preview options.
// Does not promise that a later source open/finish supports the chosen pipeline.
// Rules requiring InitialImage, decoder-dependent geometry and multiframe files
// fail closed (-2). RAW contents are identified regardless of filename suffix,
// as with source open. NULL options means FULL/default demosaic/no lens override.
// -1 invalid arguments/struct size; -2 unsupported/load/internal failure.
// On failure clears known fields within caller size, preserves struct_size and
// oversized tails. On success publishes the complete snapshot under engine lock.
int RAWENGINE_API rte_raw_source_get_metadata(const char* filename,
                                             const rte_decode_options* options,
                                             rte_raw_source_metadata* out);

// V2 per-handle stage query, without extending rte_linear_rgb_view.
// Returns 0 on success, -1 for invalid arguments/handle, -2 on internal failure.
// When out is non-NULL it is set to UNKNOWN on failure. Optional consumers must
// resolve the version symbol and require >=2 before resolving these V2 symbols.
int RAWENGINE_API rte_raw_session_get_stage(const rte_raw_session* session,
                                           rte_raw_session_stage* out);

// V3: copies immutable open-time noise evidence for either session stage.
// Returns 0 even when unprofiled/working-invalid: inspect independent flags.
// Reference A/B MUST NOT be used as calibrated working-RGB coefficients.
// Snapshot is unaffected by finish (even edited input) and survives close in
// caller storage. All calls use the engine-global lock. Require ABI >=3.
// -1 invalid handle/output/size, -2 internal failure. Failure clears known
// fields within supplied size, preserving struct_size; larger tails untouched.
int RAWENGINE_API rte_raw_session_get_noise_info(const rte_raw_session* session,
                                                rte_raw_noise_info* out);

// V5 independent, immutable reference approximation. No physical calibration
// prerequisite; inspect reference_usable, not V3 working_model_valid. See the
// numeric contract in rte_reference_noise_model. Same size/error/lock semantics
// as get_noise_info. A successful fallback query still exports reference A/B.
int RAWENGINE_API rte_raw_session_get_reference_noise_model(const rte_raw_session* session,
                                                           rte_reference_noise_model* out);

// V4. Set struct_size; requires the complete known struct. Failure clears only
// known fields within caller size, preserves struct_size and oversized tails.
// Snapshot is immutable across finishes; output dimensions can differ (crop).
int RAWENGINE_API rte_raw_session_get_dimensions(const rte_raw_session* session,
                                                rte_raw_session_dimensions* out);

// Set view->struct_size before calling. Other fields are cleared on failure.
// data is borrowed until close, including across finish; copy it before editing.
// Do not race close with use of the borrowed pointer. Library calls are serialized
// by a single internal lock; callers must still coordinate borrowed memory use.
int RAWENGINE_API rte_raw_session_get_linear(const rte_raw_session* session,
                                            rte_linear_rgb_view* view);

// V7 white balance. Camera as-shot white and the target->as-shot transform for
// the session source, mirroring the PRO/pomraw RAW white-balance contract.
// as_shot_xy receives the CIE 1931 xy of the camera as-shot white (always set
// on success). target_xy (NULL = as-shot) selects a target white; transform
// receives the row-major 3x3 applied in linear ProPhoto that renders a plane
// balanced at as-shot as if balanced at target (identity when target is NULL
// or equals as-shot). Returns 0 on success, -1 invalid args/handle, -2 on
// failure (no profile/unsupported). Require ABI >= 7.
int RAWENGINE_API rte_raw_session_get_white_balance(const rte_raw_session* session,
                                                    const double* target_xy,
                                                    double* as_shot_xy,
                                                    double* transform);

// V7. CIE 1931 xy of the white that renders prophoto_rgb (linear ProPhoto,
// nominal 0..65535) neutral, using the session's DCP profile. Returns 0 on
// success, -1 invalid args/handle/non-finite input, -2 on failure. ABI >= 7.
int RAWENGINE_API rte_raw_session_neutral_white(const rte_raw_session* session,
                                                const double* prophoto_rgb,
                                                double* white_xy);

// V8 stateless as-shot white: resolve the camera as-shot white (CIE 1931 xy)
// for a RAW file WITHOUT demosaic, finish or session creation. Loads only the
// RAW metadata/cam_mul and resolves the same DCP the session path would, so the
// result matches rte_raw_session_get_white_balance's as_shot_xy for the same
// file and options. Intended for instant UI display on image switch before a
// preview renders. Init must precede the call; RAW contents are identified
// regardless of filename suffix. NULL options means FULL/default demosaic/no
// lens override (demosaic/lens never affect the result but are validated for
// parity with source open). options->color_pipeline selects the same pipeline
// as the session (SCENE_LINEAR_DNG applies its DCP choice and camera
// calibration, ABI >= 10). as_shot_xy (2 doubles) is set only on success.
// Returns 0 on success, -1 invalid arguments, -2 on load/no-profile/unsupported.
// Require ABI >= 8.
int RAWENGINE_API rte_raw_get_as_shot_white(const char* filename,
                                            const rte_decode_options* options,
                                            double* as_shot_xy);

// V9 render-at-white. Re-render the retained source at target_xy (CIE 1931 xy),
// applying white balance as positive camera gains BEFORE the color matrix (like
// a fresh decode at that white) WITHOUT re-decoding/re-demosaicing. view
// receives a borrowed pointer to tightly packed RGBRGB linear ProPhoto floats
// (same units/layout as rte_raw_session_get_linear), valid until the next
// render-at-white call or session close. Requires a source session opened with
// demosaic retention; returns 0 on success, -1 invalid args/handle, -2 when
// unavailable (non-RAW / no DCP / demosaic flushed). Require ABI >= 9.
int RAWENGINE_API rte_raw_session_render_at_white(rte_raw_session* session,
                                                  const double* target_xy,
                                                  rte_linear_rgb_view* view);

// V10 color context of a source session at white_xy (CIE 1931; NULL = the white
// the current plane was rendered at). Fails (-2) for legacy sessions without a DCP.
// Pointers inside out are borrowed until the next call on this session or close.
// Returns 0 on success, -1 invalid args/handle/size, -2 unavailable. ABI >= 10.
int RAWENGINE_API rte_raw_session_get_color_context(rte_raw_session* session,
                                                    const double* white_xy,
                                                    rte_raw_color_context* out);

// NULL + count=0 is the lossless no-edit path (no interleaved roundtrip).
// Otherwise edited must contain exactly view.count finite floats in the same
// layout/units. Input is borrowed only for this call. Session remains reusable.
// RGBA ownership is independent of the session; release with rte_image_buffer_free.
int RAWENGINE_API rte_raw_session_finish(rte_raw_session* session,
                                        const float* edited, uint64_t count,
                                        rte_image_buffer* out);
// NULL is allowed. A closed handle must not be used again.
int RAWENGINE_API rte_raw_session_close(rte_raw_session* session);

// 释放 rte_decode / rte_raw_session_finish 输出的缓冲区并清零结构体。
int RAWENGINE_API rte_image_buffer_free(rte_image_buffer* buffer);

// ===== 参数默认值 =====

// 镜头参数默认值：AUTO 模式 + 畸变校正开启
void RAWENGINE_API rte_lens_options_default(rte_lens_options* options);

// 去噪参数默认值（字段默认值见 rte_denoise_options 注释）
void RAWENGINE_API rte_denoise_options_default(rte_denoise_options* options);

// ===== lensfun 相机/镜头数据库查询 =====

// 查询所有相机，结果需用 rte_camera_list_free 释放
int RAWENGINE_API rte_camera_list(rte_camera_entry** out, int* count);
int RAWENGINE_API rte_camera_list_free(rte_camera_entry* list, int count);

// 查询所有镜头，结果需用 rte_lens_list_free 释放
int RAWENGINE_API rte_lens_list(rte_lens_entry** out, int* count);
int RAWENGINE_API rte_lens_list_free(rte_lens_entry* list, int count);

// 从文件 EXIF 自动识别相机和镜头，索引对应 list 接口返回的下标，-1 = 未识别
int RAWENGINE_API rte_detect_lens(const char* filename, rte_lens_detection* out);

#ifdef __cplusplus
}
#endif

#endif
