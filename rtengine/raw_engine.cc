// raw_engine.cc - RawTherapee adaptation of raw/RAWEngine/raw_engine.cc
// Ported to use RawTherapee's own libraw and App/Options infrastructure.

#include "raw_engine.h"
#include "rawimage.h"
#include "working_image_session.h"
#include "simpleprocess_geometry.h"
#include "rawperf.h"
#include "raw_omp_trace.h"
#include "rte_mem_census.h" // [MemCensus] 临时内存定位探针，定位完移除


#ifdef __GNUC__
#if defined(__FAST_MATH__)
#error Using the -ffast-math CFLAG is known to lead to problems. Disable it to compile RawEngine.
#endif
#endif

#include "procparams.h"
#include "profilestore.h"
#include "raw_engine_error_def.h"
#include "rtengine.h"
#include "rtapp.h"
#include "rtgui/config.h"
#include "rtgui/options.h"
#include "rtgui/pathutils.h"
#include "rtgui/version.h"
#include <cstdlib>
#include <cstring>
#include <giomm.h>
#include <iostream>
#include <fstream>

#include <locale.h>
#include <tiffio.h>
#if defined(__ANDROID__)
#include <android/log.h>
#endif
#if defined(_OPENMP)
#include <omp.h>
#endif


#ifdef _OPENMP
#include <omp.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "rtgui/paramsedited.h"

#ifndef _WIN32
#include <glib.h>
#include <glib/gstdio.h>
#include <glibmm/fileutils.h>
#include <glibmm/threads.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <TargetConditionals.h>
#endif
#else
// >>> 修正 winsock2.h 顺序开始
#include <winsock2.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
// <<< 修正 winsock2.h 顺序结束
#include "conio.h"
#include <glibmm/thread.h>
#include <shlobj.h>
#include <windows.h>
#endif

#include "rawimagesource.h"  // findInputProfile
#include "ppp_compat/scene_linear_levels.h"
#include "imagefloat.h"

// Fallback for compile-time path macros not defined by RawTherapee's CMake
#ifndef EXTERNAL_PATH
#define EXTERNAL_PATH ""
#endif
#include "dcp.h"             // DCPProfile*
#include "rtlensfun.h"       // LFDatabase, LFCamera, LFLens
#include <lcms2.h>

#include <cmath>
#include <iomanip>
#include <string>
#include <vector>
#include <sstream>
#include <stdexcept>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <limits>

#include <functional>
#include <vector>

#include <exiv2/exiv2.hpp>
#ifdef _WIN32
#include "exiv2_utf8.h"
#endif
#include <glibmm/ustring.h>
#include <libraw/libraw.h>

#include <chrono>
// Set this to 1 to make RT work when started with Eclipse and arguments, at least on Windows platform
#define ECLIPSE_ARGS 0
#define CROP_COORD_SPACE_SENSOR 1

// Stores paths to data files. These must not be namespace-scope Glib::ustring
// objects: the iOS static build can run C++ initializers before GLib's quark
// tables have been initialized. Construct the state on first RawEngine use,
// after rte_engine_init() has entered the controlled initialization path.

struct RawEnginePathState {
    Glib::ustring argv0;
    Glib::ustring creditsPath;
    Glib::ustring licensePath;
    Glib::ustring externalPath;
    Glib::ustring argv1;
};

RawEnginePathState& rawengine_path_state()
{
    static RawEnginePathState state;
    return state;
}

#define argv0 (rawengine_path_state().argv0)
#define creditsPath (rawengine_path_state().creditsPath)
#define licensePath (rawengine_path_state().licensePath)
#define externalPath (rawengine_path_state().externalPath)
#define argv1 (rawengine_path_state().argv1)

static constexpr int NON_FF_WIDTH_TH = 5000;

using namespace rtengine::procparams;

namespace {
bool fast_export = true;

// Never acquire a caller's imgdecode lock: all ABI entry points that touch
// engine-global state share this library lock, regardless of their caller.
std::recursive_mutex& rawengine_mutex()
{
    static std::recursive_mutex mutex;
    return mutex;
}

struct InitialImageRelease {
    void operator()(rtengine::InitialImage* image) const {
        if (image) image->decreaseRef();
    }
};
using InitialImageOwner = std::unique_ptr<rtengine::InitialImage, InitialImageRelease>;
struct WorkingSessionRelease {
    void operator()(rtengine::WorkingImageSession* session) const {
        rtengine::destroyWorkingImageSession(session);
    }
};
struct BufferRelease {
    void*& data;
    ~BufferRelease() { std::free(data); }
};

std::map<std::string, std::string>& external_dcp_map()
{
    static std::map<std::string, std::string> value;
    return value;
}
} // namespace

struct rte_raw_session {
    std::unique_ptr<rtengine::WorkingImageSession, WorkingSessionRelease> working;
    InitialImageOwner initial;
    bool crop_enabled = false;
    bool fallback_crop = false;
    // 方案A：crop 来自 EXIF 兜底裁切的提升（native 决策块），finish 据此报告
    // fallback_crop_applied，与 rte_decode 路径语义一致。
    bool crop_from_fallback = false;
    int crop_x = 0, crop_y = 0, crop_w = 0, crop_h = 0;
    int sensor_w = 0, sensor_h = 0, orientation = 1;
    rte_raw_session_stage stage = RTE_RAW_SESSION_STAGE_POST_TRANSFORM;
    int color_pipeline = RTE_COLOR_PIPELINE_LEGACY;
    // 方案A：FULL 分辨率下 crop 后的最终输出尺寸（scale 无关），finish 据此直接填充输出。
    int original_width = 0, original_height = 0;
    // open 时缓存的 native 尺寸（会话路径的 decode_impl 出参）。
    int native_cache_w = 0, native_cache_h = 0;
    // 最近一次 get_color_context 的借用存储。
    rtengine::SessionColorContext color_context;
};

static std::set<const rte_raw_session*>& rawengine_sessions()
{
    static std::set<const rte_raw_session*> sessions;
    return sessions;
}

struct DecodeCtx {
    rtengine::InitialImage* ii = nullptr;
    Glib::ustring fname;
    std::string   extLower;
    std::string   make;
    std::string   model; // 下划线已替空格
    int           previewType = (int)RTE_SCALE_FULL;

    bool          isRaw = true;
    const std::map<std::string,std::string>* externalDcp = nullptr;
};

struct CropBox { 
    int x=0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool ok = false;
    std::string source;
};

struct CanonCIOrientIdx { 
    const char* model; 
    size_t idx0; 
};

// 规则接口
struct ModelRule {
    std::function<bool(const DecodeCtx&)> match;
    std::function<void(const DecodeCtx&, rtengine::procparams::ProcParams&)> apply;
    int priority = 0;
    // Opt in only after auditing the ENTIRE apply callback and its callees:
    // no InitialImage access, pixel loads, or geometry inferred from pixels.
    bool metadataSafe = false;

    ModelRule() = default;

    ModelRule(std::function<bool(const DecodeCtx&)> m,
              std::function<void(const DecodeCtx&, rtengine::procparams::ProcParams&)> a,
              int p, bool metadataSafe_ = false)
        : match(std::move(m)), apply(std::move(a)), priority(p),
          metadataSafe(metadataSafe_) {}
};

std::vector<ModelRule>& model_rules()
{
    static std::vector<ModelRule> value;
    return value;
}

#define _model_rules (model_rules())
const CanonCIOrientIdx kCanonCIOrientTable[] = {
    { "EOS 6D",          131 },
    { "EOS 6D Mark II",  154 },
    { "EOS R5",          148 },
    { "EOS R8",          148 },
    { "EOS 5D Mark IV",  149 }, // CameraInfo offset 0x95
    // 如需其它机型，在这里补
};

int64_t get_long_value_by_exiv(const Exiv2::Value& value, size_t index = 0) {
    return value.toInt64(index);
}

// ======================= 公共小工具 =======================

static inline std::string to_lowercase(const std::string& str) {
    std::string result = str;
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c){ return std::tolower(c); });
    return result;
}

static std::map<std::string, std::string> find_dcp_files(const std::string& directory_path) {
    std::map<std::string, std::string> file_map;
    GFile* directory = g_file_new_for_path(directory_path.c_str());
    GError* error = nullptr;

    GFileEnumerator* enumerator = g_file_enumerate_children(
        directory,
        G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NONE,
        nullptr,
        &error);

    if (!enumerator) {
        std::cerr << "无法打开目录：" << (error ? error->message : "未知错误") << std::endl;
        if (error) g_error_free(error);
        g_object_unref(directory);
        return file_map;
    }

    GFileInfo* info = nullptr;
    while ((info = g_file_enumerator_next_file(enumerator, nullptr, &error)) != nullptr) {
        const gchar* name = g_file_info_get_name(info);
        GFileType type = g_file_info_get_file_type(info);

        if (type == G_FILE_TYPE_REGULAR) {
            if (g_str_has_suffix(name, ".dcp")) {
                gchar* full_path = g_build_filename(directory_path.c_str(), name, nullptr);
                file_map[to_lowercase(name)] = full_path;
                g_free(full_path);
            }
        }
        g_object_unref(info);
    }

    if (error) {
        std::cerr << "读取目录时出错：" << error->message << std::endl;
        g_error_free(error);
    }

    g_object_unref(enumerator);
    g_object_unref(directory);
    return file_map;
}

bool dontLoadCache(int argc, char** argv);

// ===== Exiv2 / LibRaw =====

inline std::string to_u8(const Glib::ustring& s) { return s.raw(); }

#ifdef _WIN32
std::wstring ustring_to_wstring(const Glib::ustring& ustr) {
    if (ustr.empty()) {
        return L"";
    }
    
    // 获取所需的缓冲区大小
    int wide_len = MultiByteToWideChar(CP_UTF8, 0, ustr.c_str(), -1, nullptr, 0 );
    if (wide_len == 0) {
        return L"";
    }
    std::wstring wstr;
    wstr.resize(wide_len);
    
    // 执行转换
    int result = MultiByteToWideChar(CP_UTF8, 0, ustr.c_str(), -1, &wstr[0], wide_len);
    if (result == 0) {
        return L"";
    }
    
    wstr.resize(wcslen(wstr.c_str()));
    return wstr;
}
#endif

inline std::unique_ptr<Exiv2::Image> open_image_cross(const Glib::ustring& fname) {
#ifdef _WIN32
    return rtengine::openExifForRead(to_u8(fname));
#else
    return Exiv2::ImageFactory::open(to_u8(fname));
#endif
}

inline void print_exiv2_kv(const Exiv2::Metadatum& md) {
    std::cout << "  " << md.key()
              << "  [" << md.typeName() << ", count=" << md.count() << "]"
              << " = " << md.toString() << "\n";
}

inline void dump_all_metadata(const rtengine::InitialImage* ii) {
    if (!ii || !ii->getMetaData()) {
        std::cerr << "[MetaDump] InitialImage or MetaData is null.\n";
        return;
    }
    const auto fname = ii->getMetaData()->getFileName();
    std::cout << "================= Exiv2 Full Metadata =================\n";
    std::cout << "File              : " << to_u8(fname) << "\n";
    try {
        auto img = open_image_cross(fname);
        if (!img) {
            std::cerr << "[MetaDump] Exiv2::ImageFactory::open failed.\n";
            return;
        }
        img->readMetadata();
        Exiv2::ExifData& exif = img->exifData();
        for (const auto& md : exif) {
            print_exiv2_kv(md);
        }
    } catch (const Exiv2::Error& e) {
        std::cerr << "[MetaDump] Exiv2 error: " << e.what() << "\n";
    } catch (const std::exception& e) {
        std::cerr << "[MetaDump] std::exception: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "[MetaDump] Unknown exception.\n";
    }
    std::cout << "=======================================================\n";
}


int check_libraw_open(std::shared_ptr<LibRaw> raw_ptr, const Glib::ustring& fname) {
#ifdef _WIN32
    auto w_path = ustring_to_wstring(fname);
    return raw_ptr->open_file(w_path.c_str());
#else
    return raw_ptr->open_file(fname.c_str());
#endif
}

bool checkSonyDecoder(const char* filename) {
    std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
    if (check_libraw_open(raw_ptr, filename) != LIBRAW_SUCCESS) {
        return false;
    }
    libraw_decoder_info_t di{};
    if (raw_ptr->get_decoder_info(&di) != LIBRAW_SUCCESS) {
        raw_ptr->recycle();
        return false;
    }
    std::string decoder = di.decoder_name ? di.decoder_name : "";
    raw_ptr->recycle();
    if (decoder == "sony_ycbcr_load_raw()") {
        return false;
    }
    return true;
}

void map_sensor_crop_to_display(int orientation, int fullW, int fullH,
                                       int& x, int& y, int& w, int& h,
                                       int& outW, int& outH)
{
    outW = fullW; outH = fullH;
    switch (orientation) {
    case 1: break;
    case 3: x = fullW - (x + w); y = fullH - (y + h); break;
    case 6: { int nx = fullH - (y + h), ny = x, nw = h, nh = w; x = nx; y = ny; w = nw; h = nh; outW = fullH; outH = fullW; break; }
    case 8: { int nx = y, ny = fullW - (x + w), nw = h, nh = w; x = nx; y = ny; w = nw; h = nh; outW = fullH; outH = fullW; break; }
    case 2: x = fullW - (x + w); break;
    case 4: y = fullH - (y + h); break;
    case 5: { int nx = y, ny = x, nw = h, nh = w; x = nx; y = ny; w = nw; h = nh; outW = fullH; outH = fullW; break; }
    case 7: { int nx = fullH - (y + h), ny = fullW - (x + w), nw = h, nh = w; x = nx; y = ny; w = nw; h = nh; outW = fullH; outH = fullW; break; }
    default: break;
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + w > outW) w = outW - x;
    if (y + h > outH) h = outH - y;
    if (w < 1) w = 1; 
    if (h < 1) h = 1;
}

int clampi(int v, int lo, int hi) { if (v < lo) return lo; if (v > hi) return hi; return v; }

void sanitize_crop_even_align(int& x,int& y,int& w,int& h, int fullW,int fullH) {
    if (fullW <= 0 || fullH <= 0) return;
    if (x < 0) x = 0; 
    if (y < 0) y = 0;
    if (x & 1) x = (x > 0) ? x - 1 : 0;
    if (y & 1) y = (y > 0) ? y - 1 : 0;
    if (w < 1) w = 1; 
    if (h < 1) h = 1;
    if (x + w > fullW) { int over = x + w - fullW; x = (x > over) ? (x - over) : 0; }
    if (y + h > fullH) { int over = y + h - fullH; y = (y > over) ? (y - over) : 0; }
    if (x + w > fullW) w = fullW - x;
    if (y + h > fullH) h = fullH - y;
    if (w & 1) { if (w > 1) --w; }
    if (h & 1) { if (h > 1) --h; }
    if (w < 1) w = 1; 
    if (h < 1) h = 1;
}

void sanitize_7m4_crop_even_align(int& x,int& y,int& w,int& h, int fullW,int fullH) {
    if (fullW <= 0 || fullH <= 0) return;

    // 起点先落入合法范围（向下取偶）
    if (x < 0) x = 0; 
    if (y < 0) y = 0;
    if (x & 1) x = (x > 0) ? x - 1 : 0;
    if (y & 1) y = (y > 0) ? y - 1 : 0;

    if (w < 1) w = 1; 
    if (h < 1) h = 1;

    // 若越界，优先把起点向左/上挪回去（尽量不改 w/h）
    if (x + w > fullW) {
        int over = x + w - fullW;
        x = (x > over) ? (x - over) : 0;
    }
    if (y + h > fullH) {
        int over = y + h - fullH;
        y = (y > over) ? (y - over) : 0;
    }

    // 再检查仍越界就缩 w/h（极少见）
    if (x + w > fullW) w = fullW - x;
    if (y + h > fullH) h = fullH - y;

    // Bayer 偶数：必要时各自减 1
    if (w & 1) { if (w > 1) --w; }
    if (h & 1) { if (h > 1) --h; }

    if (w < 1) w = 1; 
    if (h < 1) h = 1;
}


std::string lower_copy(std::string s) {
    for (size_t i=0;i<s.size();++i) s[i] = (char)std::tolower((unsigned char)s[i]);
    return s;
}

bool get_pair_int(const Exiv2::Value& v, int& a, int& b) {
    try { 
        if ((int)v.count() >= 2) { 
            a = get_long_value_by_exiv(v, 0); 
            b = get_long_value_by_exiv(v, 1); 
            return true; 
        } 
    } catch(...) {}
    return false;
}

Exiv2::Image::UniquePtr read_exif_image(const Glib::ustring& fname) {
    try {
        auto imgOut = open_image_cross(fname);
        if (!imgOut.get()) {
            return Exiv2::Image::UniquePtr();
        }
        imgOut->readMetadata();
        return imgOut;
    } catch(...) {
         return Exiv2::Image::UniquePtr();
     }
}

int read_exif_orientation(const Glib::ustring& fname) {
    try {
        auto img = read_exif_image(fname);
        if (!img.get()) return 1;

        const Exiv2::ExifData& exif = img->exifData();
        for (Exiv2::ExifData::const_iterator it = exif.begin(); it != exif.end(); ++it) {
            std::string k = it->key();
            for (size_t i=0;i<k.size();++i) k[i] = (char)std::tolower((unsigned char)k[i]);
            if (k.find("orientation") != std::string::npos) {
                try {
                    int o = (int)get_long_value_by_exiv(it->value());
                    if (o >= 1 && o <= 8) return o;
                } catch (...) {}
            }
        }
    } catch (...) {}
    return 1;
}

void parse_crops_from_exif(const Exiv2::ExifData& exif,
                                  bool& hasSony, int& sx,int& sy,int& sw,int& sh,
                                  bool& hasDef,  int& dx,int& dy,int& dw,int& dh,
                                  bool& hasAA,   int& top,int& left,int& bottom,int& right)
{
    hasSony = hasDef = hasAA = false;
    sx=sy=sw=sh=dx=dy=dw=dh=top=left=bottom=right=0;

    const Exiv2::Metadatum *sony_tl=NULL,*sony_sz=NULL, *def_org=NULL,*def_sz=NULL, *aa=NULL;

    for (Exiv2::ExifData::const_iterator it = exif.begin(); it!=exif.end(); ++it) {
        std::string k = lower_copy(it->key());
        if (!sony_tl && (k.find(".0x74c7")!=std::string::npos || k.find("sonycroptopleft")!=std::string::npos)) sony_tl = &(*it);
        else if (!sony_sz && (k.find(".0x74c8")!=std::string::npos || k.find("sonycropsize")!=std::string::npos)) sony_sz = &(*it);
        if (!def_org && k.find("defaultcroporigin")!=std::string::npos) def_org = &(*it);
        else if (!def_sz && k.find("defaultcropsize")!=std::string::npos) def_sz = &(*it);
        if (!aa && k.find("activearea")!=std::string::npos) aa = &(*it);
    }

    if (sony_tl && sony_sz &&
        get_pair_int(sony_tl->value(), sx, sy) &&
        get_pair_int(sony_sz->value(), sw, sh) &&
        sw>0 && sh>0) {
        hasSony = true;
    }
    if (def_org && def_sz &&
        get_pair_int(def_org->value(), dx, dy) &&
        get_pair_int(def_sz->value(), dw, dh) &&
        dw>0 && dh>0) {
        hasDef = true;
    }
    if (aa && aa->value().count() >= 4) {
        try {
            top    = get_long_value_by_exiv(aa->value(), 0);
            left   = get_long_value_by_exiv(aa->value(), 1);
            bottom = get_long_value_by_exiv(aa->value(), 2);
            right  = get_long_value_by_exiv(aa->value(), 3);
            if (bottom>top && right>left) hasAA = true;
        } catch(...) {}
    }
}

void infer_full_wh_from_exif_extents(const Glib::ustring& fname, const rtengine::InitialImage* ii, int& fullW, int& fullH) {
    fullW = fullH = 0;
    try {
        auto img = read_exif_image(fname);
        if (img.get() == NULL) {
            ii->getMetaData()->getDimensions(fullW, fullH); 
            return;
        }
        
        bool hasSony, hasDef, hasAA;
        int sx,sy,sw,sh, dx,dy,dw,dh, top,left,bottom,right;
        parse_crops_from_exif(img->exifData(), hasSony,sx,sy,sw,sh, hasDef,dx,dy,dw,dh, hasAA,top,left,bottom,right);

        if (hasSony) { if (sx+sw > fullW) fullW = sx+sw; if (sy+sh > fullH) fullH = sy+sh; }
        if (hasDef)  { if (dx+dw > fullW) fullW = dx+dw; if (dy+dh > fullH) fullH = dy+dh; }
        if (hasAA)   { if (right  > fullW) fullW = right; if (bottom > fullH) fullH = bottom; }

        if (fullW <= 0 || fullH <= 0) {
            ii->getMetaData()->getDimensions(fullW, fullH);
        }
    } catch(...) {
        ii->getMetaData()->getDimensions(fullW, fullH);
    }
}

void infer_7m4_full_wh_from_exif_extents(const Glib::ustring& fname, const rtengine::InitialImage* ii, int& fullW, int& fullH) {
    fullW = fullH = 0;
    try {
        auto img = read_exif_image(fname);
        if (img.get() == NULL) {
            ii->getMetaData()->getDimensions(fullW, fullH); 
            return;
        }

        bool hasSony, hasDef, hasAA;
        int sx,sy,sw,sh, dx,dy,dw,dh, top,left,bottom,right;
        parse_crops_from_exif(img->exifData(), hasSony,sx,sy,sw,sh, hasDef,dx,dy,dw,dh, hasAA,top,left,bottom,right);

        // 横向尺寸：右边界的最大值
        if (hasSony) { if (sx+sw > fullW) fullW = sx+sw; if (sy+sh > fullH) fullH = sy+sh; }
        if (hasDef)  { if (dx+dw > fullW) fullW = dx+dw; if (dy+dh > fullH) fullH = dy+dh; }
        if (hasAA)   { if (right  > fullW) fullW = right; if (bottom > fullH) fullH = bottom; }

        // 兜底（某些非 RAW 或少标签文件）
        if (fullW <= 0 || fullH <= 0) {
            ii->getMetaData()->getDimensions(fullW, fullH);
        }
    } catch(...) {
        ii->getMetaData()->getDimensions(fullW, fullH);
    }
}

static inline bool get_int_at(const Exiv2::Value& v, int idx, int& out) {
    try { 
        if (v.count() > idx) {
            out = get_long_value_by_exiv(v, idx); 
            return true; 
        } 
    } catch (...) {}
    return false;
}

// ====== 新增：仅用 EXIF 获取 fullW/fullH ======
static bool exif_get_full_wh_canon(const Exiv2::ExifData& exif, int& fullW, int& fullH,
                                   int* pLeft=nullptr, int* pTop=nullptr, int* pRight=nullptr, int* pBottom=nullptr)
{
    for (const auto& md : exif) {
        std::string k = lower_copy(md.key());
        if (k.find("canon") != std::string::npos && k.find("sensorinfo") != std::string::npos) {
            const Exiv2::Value& v = md.value();
            int n = (int)v.count();
            // 典型 5D4: [1]=6880, [2]=4544; [5..8]=L,T,R,B
            if (n >= 9) {
                int w=0,h=0,L=0,T=0,R=0,B=0;
                if (get_int_at(v, 1, w) && get_int_at(v, 2, h) && w>0 && h>0) {
                    fullW = w; fullH = h;
                    if (get_int_at(v, 5, L) && get_int_at(v, 6, T) && get_int_at(v, 7, R) && get_int_at(v, 8, B)) {
                        if (pLeft)   *pLeft   = L;
                        if (pTop)    *pTop    = T;
                        if (pRight)  *pRight  = R;
                        if (pBottom) *pBottom = B;
                    }
                    return true;
                }
            }
        }
    }
    return false;
}

static bool exif_get_full_wh(const Glib::ustring& fname, int& fullW, int& fullH)
{
    fullW = fullH = 0;
    try {
        auto img = read_exif_image(fname);
        if (!img.get()) return false;
        const Exiv2::ExifData& exif = img->exifData();

        // 1) Canon SensorInfo（最佳）
        if (exif_get_full_wh_canon(exif, fullW, fullH, nullptr, nullptr, nullptr, nullptr)) {
            return true;
        }

        // 2) CR2 原始 IFD 宽高
        auto itW = exif.findKey(Exiv2::ExifKey("Exif.Image3.ImageWidth"));
        auto itH = exif.findKey(Exiv2::ExifKey("Exif.Image3.ImageLength"));
        if (itW != exif.end() && itH != exif.end()) {
            try {
                int w = get_long_value_by_exiv(itW->value());
                int h = get_long_value_by_exiv(itH->value());
                if (w > 0 && h > 0) { fullW = w; fullH = h; return true; }
            } catch (...) {}
        }

        // 3) 兜底：像素维度（注意：这是裁后）
        auto itPX = exif.findKey(Exiv2::ExifKey("Exif.Photo.PixelXDimension"));
        auto itPY = exif.findKey(Exiv2::ExifKey("Exif.Photo.PixelYDimension"));
        if (itPX != exif.end() && itPY != exif.end()) {
            try {
                int w = get_long_value_by_exiv(itPX->value());
                int h = get_long_value_by_exiv(itPY->value());
                if (w > 0 && h > 0) { fullW = w; fullH = h; return true; }
            } catch (...) {}
        }
    } catch (...) {}
    return false;
}
// ==========================================
// 新增：Sony AspectFrame 解析
static bool read_sony_aspectframe(const Exiv2::ExifData& exif, int& x,int& y,int& w,int& h) {
    for (const auto& md : exif) {
        std::string k = lower_copy(md.key());
        if (k.find("sony") != std::string::npos && (k.find("aspectframe") != std::string::npos || k.find("aspect frame") != std::string::npos)) {
            const Exiv2::Value& v = md.value();
            int L,T,R,B;
            if (get_int_at(v,0,L) && get_int_at(v,1,T) && get_int_at(v,2,R) && get_int_at(v,3,B) && R > L && B > T) {
                x=L; y=T; w=R-L+1; h=B-T+1;
                return true;
            }
        }
    }
    return false;
}

static CropBox read_crop_from_exif(const Glib::ustring& fname) {
    CropBox cb;
    try {
        auto img = read_exif_image(fname);
        if (img.get() == NULL) {
            return cb;
        }
        const Exiv2::ExifData exif = img->exifData();

        bool hasSony, hasDef, hasAA;
        int sx,sy,sw,sh, dx,dy,dw,dh, top,left,bottom,right;
        parse_crops_from_exif(exif, hasSony,sx,sy,sw,sh, hasDef,dx,dy,dw,dh, hasAA,top,left,bottom,right);

    if (hasSony) { cb.x=sx; cb.y=sy; cb.w=sw; cb.h=sh; cb.ok=true; cb.source="sony(0x74c7/0x74c8)"; return cb; }

    // 新增：再试 Sony AspectFrame
    int ax,ay,aw,ah;
    if (read_sony_aspectframe(exif, ax,ay,aw,ah)) {
        cb.x=ax; cb.y=ay; cb.w=aw; cb.h=ah; cb.ok=true; cb.source="sony/aspectframe";
        return cb;
    }

    // 再退回 DefaultCrop / ActiveArea
    if (hasDef)  { cb.x=dx; cb.y=dy; cb.w=dw; cb.h=dh; cb.ok=true; cb.source="defaultcrop";     return cb; }
    if (hasAA)   { cb.x=left; cb.y=top; cb.w=right-left; cb.h=bottom-top; cb.ok=true; cb.source="activearea"; return cb; }

        return cb;
    } catch(...) {
        return cb;
    }
}

CropBox read_canon_crop_from_exif(const Glib::ustring& fname) {
    CropBox cb;
    try {
        auto img = read_exif_image(fname);
        if (img.get() == NULL) {
            return cb;
        }
        const Exiv2::ExifData exif = img->exifData();

        bool hasSony, hasDef, hasAA;
        int sx,sy,sw,sh, dx,dy,dw,dh, top,left,bottom,right;
        parse_crops_from_exif(exif, hasSony,sx,sy,sw,sh, hasDef,dx,dy,dw,dh, hasAA,top,left,bottom,right);
        // ---- Canon MakerNote SensorInfo -> 左上右下（含+1逻辑）
        for (const auto& md : exif) {
            std::string k = lower_copy(md.key());
            if (k.find("canon") != std::string::npos && k.find("sensorinfo") != std::string::npos) {
                const Exiv2::Value& v = md.value();
                int L,T,R,B;
                if (get_int_at(v, 5, L) && get_int_at(v, 6, T) &&
                    get_int_at(v, 7, R) && get_int_at(v, 8, B) &&
                    R > L && B > T)
                {
                    cb.x = L;
                    cb.y = T;
                    cb.w = (R - L + 1);
                    cb.h = (B - T + 1);
                    cb.ok = (cb.w > 0 && cb.h > 0);
                    cb.source = "canon/sensorinfo";
                    return cb;
                }
            }
        }
        return cb;
    } catch(...) {
        return cb;
    }
}

void map_sensor_to_display_roi(int orientation, int fullW, int fullH,
                                      int sx,int sy,int sw,int sh,
                                      int& dx,int& dy,int& dw,int& dh,
                                      int& dispFullW,int& dispFullH)
{
    dx=sx; dy=sy; dw=sw; dh=sh;
    dispFullW = fullW; dispFullH = fullH;

    switch (orientation) {
    case 1: break;
    case 3: dx = fullW - (sx + sw); dy = fullH - (sy + sh); break;
    case 6: dx = fullH - (sy + sh); dy = sx; dw = sh; dh = sw; dispFullW = fullH; dispFullH = fullW; break;
    case 8: dx = sy; dy = fullW - (sx + sw); dw = sh; dh = sw; dispFullW = fullH; dispFullH = fullW; break;
    case 2: dx = fullW - (sx + sw); break;
    case 4: dy = fullH - (sy + sh); break;
    case 5: dx = sy; dy = sx; dw = sh; dh = sw; dispFullW = fullH; dispFullH = fullW; break;
    case 7: dx = fullH - (sy + sh); dy = fullW - (sx + sw); dw = sh; dh = sw; dispFullW = fullH; dispFullH = fullW; break;
    default: break;
    }

    if (dx < 0) dx = 0; 
    if (dy < 0) dy = 0;
    if (dx + dw > dispFullW) dw = dispFullW - dx;
    if (dy + dh > dispFullH) dh = dispFullH - dy;
    if (dw < 1) dw = 1; 
    if (dh < 1) dh = 1;
}

// （保留）如果你想完全不用 LibRaw，可把整个函数和引用删掉
bool libraw_get_full_wh(const Glib::ustring& fname, int& fullW, int& fullH) {
    fullW = fullH = 0;
    try {
        std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
        if (check_libraw_open(raw_ptr, fname) != LIBRAW_SUCCESS)
            return false;
        const libraw_image_sizes_t& s = raw_ptr->imgdata.sizes;
        int right  = s.left_margin + s.width;
        int bottom = s.top_margin  + s.height;
        if (right  <= 0) right  = s.raw_width;
        if (bottom <= 0) bottom = s.raw_height;
        fullW = right; fullH = bottom;
        raw_ptr->recycle();
        return fullW > 0 && fullH > 0;
    } catch (...) {
        return false;
    }
}

// 这里改成 EXIF 优先（不再依赖 LibRaw）
void get_sensor_full_wh_robust(const Glib::ustring& fname, const rtengine::InitialImage* ii, int& fullW, int& fullH) {
    // 1) 只用 EXIF 拿 full（Canon SensorInfo / Image3 宽高 / PixelX/YDimension）
    if (exif_get_full_wh(fname, fullW, fullH) && fullW > 0 && fullH > 0) {
        return;
    }
    // 2) 退回到 extents union（默认裁边/active area/Sony 专用等）
    infer_full_wh_from_exif_extents(fname, ii, fullW, fullH);
    if (fullW > 0 && fullH > 0) {
        return;
    }
    // 3) 最后兜底：元数据维度
    ii->getMetaData()->getDimensions(fullW, fullH);
}

void get_7m4_sensor_full_wh_robust(const Glib::ustring& fname, const rtengine::InitialImage* ii, int& fullW, int& fullH) {
    infer_7m4_full_wh_from_exif_extents(fname, ii, fullW, fullH); // 你已有的函数
    if (fullW <= 0 || fullH <= 0) {
        if (!libraw_get_full_wh(fname, fullW, fullH)) {
            ii->getMetaData()->getDimensions(fullW, fullH); // 最后兜底（可能是已旋转维度，但总比 0 好）
        }
    }
}


void sensor_roi_to_fraction(int fullW,int fullH,int sx,int sy,int sw,int sh,
                                          double& fx,double& fy,double& fw,double& fh)
{
    fx = fullW > 0 ? (double)sx / (double)fullW : 0.0;
    fy = fullH > 0 ? (double)sy / (double)fullH : 0.0;
    fw = fullW > 0 ? (double)sw / (double)fullW : 0.0;
    fh = fullH > 0 ? (double)sh / (double)fullH : 0.0;
}

static void map_fraction_sensor_to_display(int orientation,
                                           double fx,double fy,double fw,double fh,
                                           double& dx,double& dy,double& dw,double& dh)
{
    dx = fx; dy = fy; dw = fw; dh = fh;
    switch (orientation) {
    case 1: break;
    case 3: dx = 1.0 - (fx + fw); dy = 1.0 - (fy + fh); break;
    case 6: dx = 1.0 - (fy + fh); dy = fx; dw = fh; dh = fw; break;
    case 8: dx = fy; dy = 1.0 - (fx + fw); dw = fh; dh = fw; break;
    case 2: dx = 1.0 - (fx + fw); break;
    case 4: dy = 1.0 - (fy + fh); break;
    case 5: dx = fy; dy = fx; dw = fh; dh = fw; break;
    case 7: dx = 1.0 - (fy + fh); dy = 1.0 - (fx + fw); dw = fh; dh = fw; break;
    default: break;
    }
    if (dx < 0) dx = 0;
    if (dy < 0) dy = 0;
    if (dx + dw > 1.0) dw = 1.0 - dx;
    if (dy + dh > 1.0) dh = 1.0 - dy;
}

bool final_fallback_fractional_crop(int outW,int outH,
                                           int sensorFullW,int sensorFullH,
                                           int sx,int sy,int sw,int sh,
                                           int orientation,
                                           void** buffer,int* length,int* width,int* height,
                                           int max_delta_px /*= 64*/,
                                           int* out_dx /*= nullptr*/,
                                           int* out_dy /*= nullptr*/)
{
    if (out_dx) *out_dx = 0;
    if (out_dy) *out_dy = 0;
    if (outW <= 0 || outH <= 0 || sensorFullW <= 0 || sensorFullH <= 0)
        return false;

    int dx,dy,dw,dh, dispFullW,dispFullH;
    map_sensor_to_display_roi(orientation, sensorFullW, sensorFullH,
                              sx,sy,sw,sh, dx,dy,dw,dh, dispFullW,dispFullH);

    const int trimR = std::max(0, dispFullW - outW);
    const int trimB = std::max(0, dispFullH - outH);
    const int availW = dispFullW - trimR;
    const int availH = dispFullH - trimB;

    int overR = (dx + dw) - availW;
    if (overR > 0) {
        int shift = std::min(dx, overR); dx -= shift; overR -= shift;
        if (overR > 0) dw -= overR;
    }
    int overB = (dy + dh) - availH;
    if (overB > 0) {
        int shift = std::min(dy, overB); dy -= shift; overB -= shift;
        if (overB > 0) dh -= overB;
    }

    if (dx < 0) { dw += dx; dx = 0; }
    if (dy < 0) { dh += dy; dy = 0; }
    if (dx + dw > outW) dw = outW - dx;
    if (dy + dh > outH) dh = outH - dy;

    if (dx & 1) { if (dx > 0) --dx; else if (dw > 1) --dw; }
    if (dy & 1) { if (dy > 0) --dy; else if (dh > 1) --dh; }
    if (dw & 1) { if (dw > 1) --dw; }
    if (dh & 1) { if (dh > 1) --dh; }

    if (dw < 1 || dh < 1) return false;

    const int dW = std::abs(outW - dw);
    const int dH = std::abs(outH - dh);
    if ((dW == 0 && dH == 0) || (dW > max_delta_px && dH > max_delta_px)) {
        return false;
    }

    const int srcStride = outW * 4;
    const int dstStride = dw   * 4;
    void* newBuf = std::malloc(dstStride * dh);
    if (!newBuf) return false;

    unsigned char* dst = (unsigned char*)newBuf;
    const unsigned char* src = (const unsigned char*)(*buffer);
    for (int r = 0; r < dh; ++r) {
        std::memcpy(dst + r*dstStride, src + ((dy + r) * srcStride + dx*4), dstStride);
    }

    std::free(*buffer);
    *buffer = newBuf;
    *width  = dw;
    *height = dh;
    *length = dstStride * dh;
    if (out_dx) *out_dx = dx;
    if (out_dy) *out_dy = dy;

    std::fprintf(stderr,
        "[EXIF-Crop][fallback-margin] -> %dx%d at (%d,%d)  (raw out %dx%d, dispFull %dx%d, trimR %d, trimB %d)\n",
        dw, dh, dx, dy, outW, outH, dispFullW, dispFullH, trimR, trimB);

    return true;
}

// ======================= 规则化（保持原逻辑） =======================

static inline bool is_non_ff_by_full_wh(const int* full_w, const int* full_h) {
    if (!full_w || !full_h) return false;
    int w = *full_w, h = *full_h;
    if (w <= 0 || h <= 0) return false;
    int eff = std::max(w, h);
    return eff < NON_FF_WIDTH_TH;
}
static inline bool is_non_ff_by_full_wh(int full_w, int full_h) {
    if (full_w <= 0 || full_h <= 0) return false;
    int eff = std::max(full_w, full_h);
    return eff < NON_FF_WIDTH_TH;
}


inline bool ieq(const std::string& a, const std::string& b) { return to_lowercase(a)==to_lowercase(b); }
inline bool icontains(const std::string& hay, const std::string& needle) {
    auto A=to_lowercase(hay), B=to_lowercase(needle); return A.find(B)!=std::string::npos;
}

bool is_sony_ycbcr(const Glib::ustring& fname) { return !checkSonyDecoder(fname.raw().c_str()); }

inline void disable_lens_all(rtengine::procparams::ProcParams& p) {
    p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::NONE;
    p.lensProf.useDist = false; p.lensProf.useVign = false; p.lensProf.useCA   = false;
    p.lensProf.distortionAmount = 1.0;
    p.lensProf.vignetteAmount = 1.0;
}
void enable_lens_auto(rtengine::procparams::ProcParams& p) {
    p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::LENSFUNAUTOMATCH;
    p.lensProf.useDist = true;  p.lensProf.useVign = true;  p.lensProf.useCA   = false;
    p.lensProf.distortionAmount = 1.0;
    p.lensProf.vignetteAmount = 1.0;
}

inline double lens_amount(const int value) {
    return std::max(0, std::min(200, value)) / 100.0;
}

static void apply_lens_override(const rte_lens_options* lp, rtengine::procparams::ProcParams& p) {
    if (!lp) return;
    switch (lp->mode) {
    case RTE_LENS_OFF:
        p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::NONE;
        p.lensProf.useDist = false;
        p.lensProf.useVign = false;
        p.lensProf.useCA   = false;
        break;
    case RTE_LENS_AUTO:
        p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::LENSFUNAUTOMATCH;
        p.lensProf.useDist = (lp->enable_distortion != 0);
        p.lensProf.useVign = (lp->enable_vignette != 0);
        p.lensProf.useCA   = false;
        p.lensProf.distortionAmount = lens_amount(lp->distortion_amount);
        p.lensProf.vignetteAmount = lens_amount(lp->vignette_amount);
        break;
    case RTE_LENS_MANUAL:
        p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::LENSFUNMANUAL;
        p.lensProf.lfCameraMake  = lp->camera_make  ? lp->camera_make  : "";
        p.lensProf.lfCameraModel = lp->camera_model ? lp->camera_model : "";
        p.lensProf.lfLens        = lp->lens_name    ? lp->lens_name    : "";
        p.lensProf.useDist = (lp->enable_distortion != 0);
        p.lensProf.useVign = (lp->enable_vignette != 0);
        p.lensProf.useCA   = false;
        p.lensProf.distortionAmount = lens_amount(lp->distortion_amount);
        p.lensProf.vignetteAmount = lens_amount(lp->vignette_amount);
        break;
    }
}


void use_fast_demosaic(rtengine::procparams::ProcParams& p) {
    p.raw.bayersensor.method  = RAWParams::BayerSensor::getMethodString(RAWParams::BayerSensor::Method::AMAZE);
    p.raw.bayersensor.ccSteps = 0;
}

inline void ensure_camera_profile_fallback(rtengine::procparams::ProcParams& p) {
    if (p.icm.inputProfile.empty()) {
        p.icm.inputProfile = "(camera)";
    }
}

void set_dirpyr_denoise(rtengine::procparams::ProcParams& p) {
    p.dirpyrDenoise.enabled = false;
}


void try_bind_dcp_exact(const DecodeCtx& c, rtengine::procparams::ProcParams& p) {

    // 按你原逻辑："make + model + Standard.dcp" 完整匹配
    if (c.externalDcp) {
        std::string full_name = to_lowercase(c.make + " " + c.model + " Standard.dcp");
        auto it = c.externalDcp->find(full_name);
        if (it != c.externalDcp->end()) {
            p.icm.inputProfile = it->second;
            return;
        }
    }
    // 若未匹配，留空，由各分支/默认再设置其它 icm 行为
    // ensure_camera_profile_fallback(p);
}



void apply_exif_crop_display_mode(const DecodeCtx& c, rtengine::procparams::ProcParams& p) {
    CropBox cb = read_crop_from_exif(c.fname);
    if (!cb.ok) { std::fprintf(stderr,"[EXIF-Crop] none\n"); return; }
    int sensorW=0, sensorH=0;
    get_sensor_full_wh_robust(c.fname, c.ii, sensorW, sensorH);
    if (sensorW <= 0 || sensorH <= 0) { std::fprintf(stderr,"[EXIF-Crop] full(sensor) unknown, skip\n"); return; }
    const int ori = read_exif_orientation(c.fname);

    int dx,dy,dw,dh, dispFullW, dispFullH;
    map_sensor_to_display_roi(ori, sensorW, sensorH, cb.x,cb.y,cb.w,cb.h, dx,dy,dw,dh, dispFullW,dispFullH);

    auto clip_display = [](int& x,int& y,int& w,int& h,int W,int H){
        if (x < 0) x = 0; 
        if (y < 0) y = 0;
        if (w < 1) w = 1; 
        if (h < 1) h = 1;
        if (x + w > W) w = W - x;
        if (y + h > H) h = H - y;
    };
    clip_display(dx,dy,dw,dh, dispFullW,dispFullH);

    p.resize.enabled = false;           // 关键：避免“看起来像方形”
    p.crop.enabled  = true;
    p.crop.fixratio = false;
    p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;

    // std::fprintf(stderr,
    //     "[EXIF-Crop][display-mode-applied] dispCrop=%dx%d@(x=%d,y=%d) dispFull=%dx%d src=%s ori=%d\n",
    //     dw, dh, dx, dy, dispFullW, dispFullH, cb.source.c_str(), ori);
}

static void debug_dump_exif_crop_related(const Glib::ustring& fname) {
    auto contains_ci = [](const std::string& s) {
        std::string k = s; for (auto& c:k) c = (char)std::tolower((unsigned char)c);
        // 关注 crop/defaultcrop/activearea/cropped image/边距/长宽比/方位等
        return k.find("crop")        != std::string::npos ||
               k.find("cropped")     != std::string::npos ||
               k.find("defaultcrop") != std::string::npos ||
               k.find("activearea")  != std::string::npos ||
               k.find("margin")      != std::string::npos ||
               k.find("orientation") != std::string::npos ||
               k.find("aspect")      != std::string::npos ||
               k.find("canon")       != std::string::npos; // Canon MakerNote 相关
    };
    try {
        auto img = read_exif_image(fname);
        if (!img.get()) { std::cerr << "[EXIF] open fail\n"; return; }
        const Exiv2::ExifData& exif = img->exifData();

        std::cout << "============= EXIF CROP-RELATED (" << to_u8(fname) << ") =============\n";
        for (const auto& md : exif) {
            // 仅用 key 过滤；不同版本 Exiv2 的 key 形态可能略有差异，所以尽量宽松
            if (contains_ci(md.key())) {
                std::cout << "  " << md.key()
                          << "  [" << md.typeName() << ", count=" << md.count() << "]"
                          << " = " << md.toString() << "\n";
            }
        }
        std::cout << "=====================================================================\n";

        // 附带打印 LibRaw 的活动区，帮助你对照“传感器坐标系”的可用范围（可留作调试）
        try {
            std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
            if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                const auto& s = raw_ptr->imgdata.sizes;
                std::cout << "[LibRaw] left_margin="  << s.left_margin
                          << " top_margin="          << s.top_margin
                          << " width="               << s.width
                          << " height="              << s.height
                          << " raw_width="           << s.raw_width
                          << " raw_height="          << s.raw_height
                          << "\n";
                raw_ptr->recycle();
            }
        } catch (...) {}
    } catch (const Exiv2::Error& e) {
        std::cerr << "[EXIF] " << e.what() << "\n";
    } catch (...) {
        std::cerr << "[EXIF] unknown error\n";
    }
}
static void debug_dump_exif_all(const Glib::ustring& fname) {
    try {
        auto img = read_exif_image(fname);
        if (!img.get()) { std::cerr << "[EXIF] open fail\n"; return; }
        const Exiv2::ExifData& exif = img->exifData();

        std::cout << "================= EXIF ALL (" << to_u8(fname) << ") =================\n";
        for (const auto& md : exif) {
            std::cout << "  " << md.key()
                      << "  [" << md.typeName() << ", count=" << md.count() << "]"
                      << " = " << md.toString() << "\n";
        }
        std::cout << "=====================================================================\n";
    } catch (const Exiv2::Error& e) {
        std::cerr << "[EXIF] " << e.what() << "\n";
    } catch (...) {
        std::cerr << "[EXIF] unknown error\n";
    }
}

CropBox read_7m4_crop_from_exif(const Glib::ustring& fname) {
    CropBox cb;
    try {
        auto img = read_exif_image(fname);
        if (img.get() == NULL) {
            return cb;
        }
        const Exiv2::ExifData exif = img->exifData();
        bool hasSony, hasDef, hasAA;
        int sx,sy,sw,sh, dx,dy,dw,dh, top,left,bottom,right;
        parse_crops_from_exif(exif, hasSony,sx,sy,sw,sh, hasDef,dx,dy,dw,dh, hasAA,top,left,bottom,right);

        if (hasSony) { cb.x=sx; cb.y=sy; cb.w=sw; cb.h=sh; cb.ok=true; cb.source="sony(0x74c7/0x74c8)"; return cb; }
        if (hasDef)  { cb.x=dx; cb.y=dy; cb.w=dw; cb.h=dh; cb.ok=true; cb.source="defaultcrop";     return cb; }
        if (hasAA)   { cb.x=left; cb.y=top; cb.w=right-left; cb.h=bottom-top; cb.ok=true; cb.source="activearea"; return cb; }

        return cb;
    } catch(...) {
        return cb;
    }
}


inline bool approx(double a, double b, double rel=1e-6, double abs=1e-9) {
    return std::fabs(a - b) <= std::max(rel * std::max(std::fabs(a), std::fabs(b)), abs);
}


inline int read_flash_value(const Glib::ustring& fname) {
    try {
        auto image = read_exif_image(fname);
        if (image.get() == nullptr) {
            return -1;
        }
        Exiv2::ExifData& exif = image->exifData();

        auto it = exif.findKey(Exiv2::ExifKey("Exif.Photo.Flash"));
        if (it != exif.end()) {
            // 某些相机会写成 Short/Long，统一转成 long 再截断为 int
            long v = get_long_value_by_exiv(it->value());
            if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) {
                return -1;
            }
            return v;
        }
    } catch (const std::exception& e) {
        
        std::cerr << "read_flash_value error: " << e.what() << std::endl;
    } catch (...) {
    }
    return -1; // 未找到/读取失败
}

// 解析辅助
inline int flash_mode_bits(int flashVal) {            // bit3-4
    return (flashVal >> 3) & 0x3;
}
inline bool flash_is_compulsory_off(int flashVal) {   // 强制关闭
    return flashVal >= 0 && flash_mode_bits(flashVal) == 1;
}
inline bool flash_is_compulsory_on(int flashVal) {    // 强制开启
    return flashVal >= 0 && flash_mode_bits(flashVal) == 2;
}
inline bool flash_is_auto(int flashVal) {             // 自动模式
    return flashVal >= 0 && flash_mode_bits(flashVal) == 3;
}

bool read_canon_aspectinfo(const Exiv2::ExifData& exif,
                                  int& arCode, int& cropL, int& cropT, int& cropW, int& cropH)
{
    for (const auto& md : exif) {
        std::string k = lower_copy(md.key());
        if (k.find("canon") != std::string::npos && k.find("aspectinfo") != std::string::npos) {
            const Exiv2::Value& v = md.value();
            int r=0, iw=0, ih=0, cl=0, ct=0;
            // 布局：0=AspectRatio, 1=ImageWidth, 2=ImageHeight, 3=CroppedImageLeft, 4=CroppedImageTop
            if (get_int_at(v,0,r) && get_int_at(v,1,iw) && get_int_at(v,2,ih)
             && get_int_at(v,3,cl) && get_int_at(v,4,ct) && iw>0 && ih>0) {
                arCode = r; cropW = iw; cropH = ih; cropL = cl; cropT = ct;
                return true;
            }
        }
    }
    return false;
}

CropBox read_canon6d_crop_from_exif(const Glib::ustring& fname) {
    CropBox cb;
    try {
        auto img = read_exif_image(fname);
        if (img.get() == NULL) {
            return cb;
        }
        const Exiv2::ExifData exif = img->exifData();

        // 1) 先取 SensorInfo 安全区域
        int L=-1,T=-1,R=-1,B=-1;
        bool haveSensor = false;
        for (const auto& md : exif) {
            std::string k = lower_copy(md.key());
            if (k.find("canon") != std::string::npos && k.find("sensorinfo") != std::string::npos) {
                const Exiv2::Value& v = md.value();
                if (get_int_at(v,5,L) && get_int_at(v,6,T) && get_int_at(v,7,R) && get_int_at(v,8,B) && R>L && B>T) {
                    haveSensor = true;
                }
                break;
            }
        }
        if (!haveSensor) return cb;

        // 安全区域（3:2）：先作为基准
        int safeX = L, safeY = T, safeW = (R - L + 1), safeH = (B - T + 1);
        cb.x = safeX; cb.y = safeY; cb.w = safeW; cb.h = safeH; cb.ok = true; cb.source = "canon/sensorinfo";

        // 2) 如有 AspectInfo（机内长宽比），则在安全区域上进一步裁切（对齐 ACR）
        int arCode=0, aL=0, aT=0, aW=0, aH=0;
        if (read_canon_aspectinfo(exif, arCode, aL, aT, aW, aH)) {
            // 注意：CroppedImageLeft/Top 是“相对于安全区域”的偏移（6D 实测为 0,285）
            int ax = safeX + aL;
            int ay = safeY + aT;
            int aw = std::min(aW, safeW);
            int ah = std::min(aH, safeH);

            // 与安全区域求交，避免越界
            int ix = std::max(ax, safeX);
            int iy = std::max(ay, safeY);
            int ir = std::min(ax + aw, safeX + safeW);
            int ib = std::min(ay + ah, safeY + safeH);
            if (ir > ix && ib > iy) {
                cb.x = ix; cb.y = iy; cb.w = ir - ix; cb.h = ib - iy;
                cb.source = "canon/aspectinfo";
            }
        }
        return cb;
    } catch (...) {
        return cb;
    }
}

bool canon_mn_read_orientation(const Exiv2::ExifData& exif, int& outOri)
{
    for (const auto& md : exif) {
        std::string grp = md.groupName();
        std::string key = md.key();
        std::string tag = md.tagName();
        for (auto& c: grp) c = (char)std::tolower((unsigned char)c);
        for (auto& c: key) c = (char)std::tolower((unsigned char)c);
        for (auto& c: tag) c = (char)std::tolower((unsigned char)c);

        // 只看 Canon 的 MakerNote
        if (grp.find("canon") == std::string::npos) continue;

        // 宽松匹配：cameraorientation / camera orientation / orientation
        if ( key.find("cameraorientation") == std::string::npos &&
             tag.find("cameraorientation") == std::string::npos &&
             key.find("camera orientation") == std::string::npos &&
             tag.find("camera orientation") == std::string::npos &&
             key.find("orientation")       == std::string::npos &&
             tag.find("orientation")       == std::string::npos )
        {
            continue;
        }

        // 数值型（常见：0/1/2/3）
        try {
            if (md.count() > 0) {
                long v = get_long_value_by_exiv(md.value(), 0); 
                switch (v) {             // Canon 语义
                    case 0: outOri = 1; return true; // Horizontal (normal)
                    case 1: outOri = 6; return true; // Rotate 90 CW
                    case 2: outOri = 8; return true; // Rotate 270 CW
                    case 3: outOri = 3; return true; // Rotate 180
                    default: break;
                }
            }
        } catch (...) {}

        // 字符串型（例如 "Horizontal (normal)"/"Rotate 90 CW"）
        std::string val;
        try { val = md.value().toString(); } catch (...) { val.clear(); }
        for (auto& c: val) c = (char)std::tolower((unsigned char)c);
        if (!val.empty()) {
            if (val.find("horizontal") != std::string::npos || val.find("normal") != std::string::npos) { outOri = 1; return true; }
            if (val.find("rotate") != std::string::npos && val.find("90")  != std::string::npos) { outOri = 6; return true; }
            if (val.find("rotate") != std::string::npos && val.find("270") != std::string::npos){ outOri = 8; return true; }
            if (val.find("180") != std::string::npos) { outOri = 3; return true; }
            if (val.find("90")  != std::string::npos && (val.find("cw")!=std::string::npos || val.find("clockwise")!=std::string::npos)) { outOri = 6; return true; }
            if (val.find("270") != std::string::npos && (val.find("cw")!=std::string::npos || val.find("clockwise")!=std::string::npos)) { outOri = 8; return true; }
        }
    }
    return false;
}

bool get_canon_camerainfo_blob(const Exiv2::ExifData& exif, std::vector<uint8_t>& out)
{
    out.clear();
    for (const auto& md : exif) {
        std::string k = md.key(); for (auto& c: k) c = (char)std::tolower((unsigned char)c);
        // 常见 key：Exif.Canon.CameraInfo / Exif.CanonFi.CameraInfo / Exif.CanonSi.CameraInfo 等
        if (k.find("canon") != std::string::npos && k.find("camerainfo") != std::string::npos) {
            try {
                Exiv2::DataBuf buf = md.dataArea();
                const uint8_t* p = NULL;
                size_t n = 0;
#if defined(EXIV2_MAJOR_VERSION)
#  if (EXIV2_MAJOR_VERSION > 0) || (EXIV2_MAJOR_VERSION == 0 && EXIV2_MINOR_VERSION >= 28)
                p = reinterpret_cast<const uint8_t*>(buf.c_data());
                n = buf.size();
#  else
                p = reinterpret_cast<const uint8_t*>(buf.pData_);
                n = buf.size_;
#  endif
#else
                p = reinterpret_cast<const uint8_t*>(buf.pData_);
                n = buf.size_;
#endif
                if (p && n) { out.assign(p, p + n); return true; }

                // 退路：当成 Byte 数组逐项读取
                if (md.count() > 0) {
                    out.reserve(md.count());
                    for (int i = 0; i < md.count(); ++i) {
                        long v = 0; 
                        try { 
                            v = get_long_value_by_exiv(md.value(), i); 
                        } catch (...) {}
                        out.push_back(static_cast<uint8_t>(v & 0xFF));
                    }
                    return !out.empty();
                }
            } catch (...) {}
        }
    }
    return false;
}

bool canon_ci_lookup_offset(const std::string& model, size_t& idx0)
{
    for (size_t i=0;i<sizeof(kCanonCIOrientTable)/sizeof(kCanonCIOrientTable[0]);++i) {
        if (strcasecmp(model.c_str(), kCanonCIOrientTable[i].model) == 0) {
            idx0 = kCanonCIOrientTable[i].idx0; return true;
        }
    }
    return false;
}

bool canon_val_to_exif(uint8_t v, int& ori) {
    switch (v) {
        case 0: ori = 1; return true;  // Horizontal (normal)
        case 1: ori = 6; return true;  // Rotate 90 CW
        case 2: ori = 8; return true;  // Rotate 270 CW
        case 3: ori = 3; return true;  // Rotate 180
        default: return false;
    }
}

bool scan_nearby_orientation_byte(const std::vector<uint8_t>& blob,
                                         size_t base, size_t& foundIdx, int& outOri)
{
    if (blob.empty()) return false;
    const size_t n = blob.size();
    const size_t lo = (base > 16 ? base - 16 : 0);
    const size_t hi = std::min(n, base + 16 + 1);

    for (size_t i = lo; i < hi; ++i) {
        int ori = 0;
        if (canon_val_to_exif(blob[i], ori)) {
            foundIdx = i;
            outOri = ori;
            std::fprintf(stderr, "[Canon-CI][scan] hit @%zu (byte=%u) -> ori=%d\n",
                         i, (unsigned)blob[i], ori);
            return true;
        }
    }
    return false;
}

bool canon_ci_read_orientation_robust(const Exiv2::ExifData& exif,
                                             const std::string& model,
                                             int& outOri)
{
    // 1) 取 blob
    std::vector<uint8_t> blob;
    if (!get_canon_camerainfo_blob(exif, blob) || blob.empty()) {
        std::fprintf(stderr, "[Canon-CI] blob not found\n");
        return false;
    }

    // 2) 表里偏移（如果有）
    size_t idx0 = 0;
    if (canon_ci_lookup_offset(model, idx0)) {
        if (idx0 < blob.size()) {
            int ori = 0;
            if (canon_val_to_exif(blob[idx0], ori)) {
                outOri = ori;
                std::fprintf(stderr, "[Canon-CI] table idx=%zu byte=%u -> ori=%d\n",
                             idx0, (unsigned)blob[idx0], ori);
                return true;
            }
            std::fprintf(stderr, "[Canon-CI] table idx=%zu invalid byte=%u, try scan\n",
                         idx0, (unsigned)blob[idx0]);
            // 3) 就在这个 idx 附近扫描一圈
            size_t found = 0;
            if (scan_nearby_orientation_byte(blob, idx0, found, outOri)) {
                std::fprintf(stderr, "[Canon-CI] use scanned idx=%zu\n", found);
                return true;
            }
        } else {
            std::fprintf(stderr, "[Canon-CI] table idx=%zu out of blob(%zu)\n", idx0, blob.size());
        }
    } else {
        std::fprintf(stderr, "[Canon-CI] no table offset for model=%s\n", model.c_str());
    }

    // 4) 没有表或表失败：给一个“通用基准”（6D/6D2 常见在 ~130，R5/R8 约 ~148），这里选 140 作为中点再扫
    size_t dummyBase = 140;
    size_t found = 0;
    if (scan_nearby_orientation_byte(blob, dummyBase, found, outOri)) {
        std::fprintf(stderr, "[Canon-CI] generic scan idx=%zu\n", found);
        return true;
    }

    // 全部失败
    return false;
}

int read_orientation_canon_only(const Glib::ustring& fname, const std::string& model)
{
    try {
        auto img = read_exif_image(fname);
        if (!img.get()) return 1;
        const Exiv2::ExifData& exif = img->exifData();

        int ori = 1;
        // 1) 尝试 MakerNote（Exiv2 大多读不到这个键，读不到就跳过）
        if (canon_mn_read_orientation(exif, ori)) {
            std::fprintf(stderr, "[Canon-MN] orientation=%d\n", ori);
            return ori;
        }
        // 2) CameraInfo 偏移 + 扫描
        if (canon_ci_read_orientation_robust(exif, model, ori)) {
            return ori;
        }
    } catch (...) {}
    // 3) 全部失败，返回 1，避免误裁剪
    std::fprintf(stderr, "[Canon-ORI] not found -> 1\n");
    return 1;
}

bool read_nikon_croparea_tag(const Exiv2::ExifData& exif,
                                    int& x,int& y,int& w,int& h)
{
    for (const auto& md : exif) {
        std::string grp = lower_copy(md.groupName());
        std::string key = lower_copy(md.key());
        std::string tag = lower_copy(md.tagName());
        if (grp.find("nikon") == std::string::npos)
            continue;

        // 兼容多种键名表现：Exiv2 可能是 "Exif.Nikon3.0x0045"，也可能解成 "CropArea"
        const bool looksCropArea =
              key.find(".croparea") != std::string::npos
           || key.find(".0x0045")  != std::string::npos
           || tag.find("0x0045")    != std::string::npos;

        if (!looksCropArea)
            continue;

        // 该标签是 Short[4] => L, T, W, H
        const Exiv2::Value& v = md.value();
        int L,T,W,H;
        if (get_int_at(v,0,L) && get_int_at(v,1,T) &&
            get_int_at(v,2,W) && get_int_at(v,3,H) &&
            W > 0 && H > 0)
        {
            x = L; y = T; w = W; h = H;
            return true;
        }
    }
    return false;
}

// Nikon MakerNote: 0x0046 == Default crop size (W,H)
bool read_nikon_defaultcropsize_tag(const Exiv2::ExifData& exif,
                                           int& w,int& h)
{
    for (const auto& md : exif) {
        std::string grp = lower_copy(md.groupName());
        std::string key = lower_copy(md.key());
        std::string tag = lower_copy(md.tagName());
        if (grp.find("nikon") == std::string::npos)
            continue;

        // 兼容多种键名表现：可能是 "Exif.Nikon3.0x0046" 或 "DefaultCropSize"
        const bool looksDefSize =
              key.find(".0x0046")            != std::string::npos
           || key.find(".defaultcropsize")   != std::string::npos
           || tag.find("0x0046")             != std::string::npos;
        if (!looksDefSize)
            continue;

        // 该标签是 Short[2] => W, H
        const Exiv2::Value& v = md.value();
        int W=0,H=0;
        if (get_int_at(v,0,W) && get_int_at(v,1,H) && W>0 && H>0) {
            w = W; h = H;
            return true;
        }
    }
    return false;
}

CropBox read_nikon_crop_from_exif(const Glib::ustring& fname) {
    CropBox cb;
    try {
        auto img = read_exif_image(fname);
        if (img.get() == NULL) {
            return cb;
        }
        const Exiv2::ExifData exif = img->exifData();
        int ax=0, ay=0, aw=0, ah=0;         // 0x0045: L,T,W,H （可视/活动区域）
        int dw=0, dh=0;                     // 0x0046: DefaultCropSize (W,H)
        const bool haveArea = read_nikon_croparea_tag(exif, ax,ay,aw,ah);
        const bool haveDefS = read_nikon_defaultcropsize_tag(exif, dw,dh);

        // if (haveArea && haveDefS) {
        //     // 将 DefaultCrop 居中放进 0x0045 的区域内
        //     int cw = std::min(dw, aw);
        //     int ch = std::min(dh, ah);
        //     int cx = ax + (int)std::lround((aw - cw) / 2.0);
        //     int cy = ay + (int)std::lround((ah - ch) / 2.0);
        //     cb.x = cx; cb.y = cy; cb.w = cw; cb.h = ch;
        //     cb.ok = true; cb.source = "nikon/0x0046(center)+0x0045";
        // } else 
        if (haveArea) {
            // 只有 0x0045：保持你原来行为（用活动区）
            cb.x = ax; cb.y = ay; cb.w = aw; cb.h = ah;
            cb.ok = true; cb.source = "nikon/croparea(0x0045)";
        } else if (haveDefS) {
            // 只有 0x0046：没有原点信息，只能从 (0,0) 起（极少见，后续会再钳制/映射）
            cb.x = 0; cb.y = 0; cb.w = dw; cb.h = dh;
            cb.ok = true; cb.source = "nikon/defaultcropsize(0x0046)";
        }
    } catch (...) {}
    return cb;
}

void map_nikon_sensor_to_display_roi(int orientation, int /*fullW*/, int /*fullH*/,
                                            int sx,int sy,int sw,int sh,
                                            int& dx,int& dy,int& dw,int& dh,
                                            int& dispFullW,int& dispFullH)
{
    // 以活动区右/下边界作为画布
    const int W = sx + sw;   // e.g. 8+6048 = 6056
    const int H = sy + sh;   // e.g. 8+4024 = 4032

    dx = sx; dy = sy; dw = sw; dh = sh;
    dispFullW = W; dispFullH = H;

    switch (orientation) {
    case 1: break;
    case 3: dx = W - (sx + sw);         dy = H - (sy + sh);       break;
    case 6: dx = H - (sy + sh);         dy = sx;  dw = sh; dh = sw; dispFullW = H; dispFullH = W; break;
    case 8: dx = sy;                    dy = W - (sx + sw);       dw = sh; dh = sw; dispFullW = H; dispFullH = W; break;
    case 2: dx = W - (sx + sw);         break;
    case 4: dy = H - (sy + sh);         break;
    case 5: dx = sy;                    dy = sx;                   dw = sh; dh = sw; dispFullW = H; dispFullH = W; break;
    case 7: dx = H - (sy + sh);         dy = W - (sx + sw);       dw = sh; dh = sw; dispFullW = H; dispFullH = W; break;
    }

    // 钳在画布内
    if (dx < 0) { dw += dx; dx = 0; }
    if (dy < 0) { dh += dy; dy = 0; }
    if (dx + dw > dispFullW) dw = dispFullW - dx;
    if (dy + dh > dispFullH) dh = dispFullH - dy;
    if (dw < 1) dw = 1; 
    if (dh < 1) dh = 1;
}

void sanitize_nikon_crop_even_align_neutral(int& x,int& y,int& w,int& h, int W,int H)
{
    // 先钳在画布内
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;

    // 不往左上挪：奇数起点 → 向前 +1；如溢出再减 w/h
    if (x & 1) { ++x; if (x + w > W && w > 1) --w; }
    if (y & 1) { ++y; if (y + h > H && h > 1) --h; }

    // 尺寸偶数化优先减尺寸，不动起点
    if (w & 1) { if (w > 1) --w; }
    if (h & 1) { if (h > 1) --h; }

    if (w < 1) w = 1; 
    if (h < 1) h = 1;
}

void set_icm_params(rtengine::procparams::ProcParams& p)
{
    p.icm.toneCurve = true;
    p.icm.applyHueSatMap = true;
    p.icm.applyLookTable = true;
    p.icm.applyBaselineExposureOffset = true;
    p.icm.workingProfile = "ProPhoto";
    p.icm.outputProfile  = "sRGB";
}

void set_tone_curve_params(rtengine::procparams::ProcParams& p)
{
    p.toneCurve.histmatching     = false;
    p.toneCurve.fromHistMatching = false;
    p.toneCurve.curveMode  = ToneCurveMode::FILMLIKE;
    p.toneCurve.hrenabled  = true;
    p.toneCurve.method     = "ColorPropagation";
}
// 构建规则（严格保持你现有分支行为）
void build_rules() {
    std::vector<ModelRule>().swap(_model_rules);
    // 规则 0：Hasselblad（.3FR/.FFF）
    // 无专用规则时会走 apply_default_rule 的直方图匹配(histmatching)，而哈苏 RAW 的
    // 内嵌缩略图本身偏暗，匹配后整图偏暗、与预期不符。这里改用「自动曝光 + 标准
    // FILMLIKE 色调曲线」的处理档（不做直方图匹配），由相机白平衡/白电平正常出图。
    _model_rules.emplace_back(
        [](const DecodeCtx& c) {
            return to_lowercase(c.make).find("hasselblad") != std::string::npos
                || c.extLower == "3fr" || c.extLower == "fff";
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p) {
            (void)c;
            disable_lens_all(p);
            // 哈苏 3FR/FFF 影调修复：
            // 之前用 autoexp(自动曝光) 会把这类有意压暗的低调片强行提亮到中性亮度，
            // 影调与原图(相机内嵌渲染)差别很大。正确做法是「直方图匹配相机内嵌预览的影调
            // (保留低调/moody) + 相机色彩配置(修色差)」，经 rawengine-cli 对比相机渲染确认最贴近。
            p.icm.inputProfile = "(cameraICC)";        // 相机色彩(DCP/矩阵)，修正色差
            p.icm.toneCurve = true;
            p.icm.applyHueSatMap = true;
            p.icm.applyLookTable = false;
            p.icm.applyBaselineExposureOffset = true;
            p.icm.workingProfile = "ProPhoto";
            p.icm.outputProfile  = "sRGB";
            p.raw.bayersensor.method = RAWParams::BayerSensor::getMethodString(
                        RAWParams::BayerSensor::Method::AMAZE);
            p.raw.bayersensor.ccSteps = 0;
            p.toneCurve.histmatching = true;           // 关键：匹配相机影调，而非 autoexp
            p.toneCurve.fromHistMatching = false;
            p.toneCurve.autoexp = false;
            p.toneCurve.hrenabled = true;
            p.toneCurve.clampOOG = true;
            p.toneCurve.curveMode = ToneCurveMode::FILMLIKE;
            use_fast_demosaic(p);
            set_dirpyr_denoise(p);
        },
        100, true);
    // 规则 1：EOS R6m2
    _model_rules.emplace_back(
        [](const DecodeCtx& c){ return ieq(c.model, "EOS R6m2"); },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            disable_lens_all(p);
            int full_w=0, full_h=0;
            c.ii->getMetaData()->getDimensions(full_w, full_h);
            if (is_non_ff_by_full_wh(full_w, full_h)) {
                p.raw.bayersensor.border = 0;
                p.resize.enabled = false;
                p.rotate.degree = 0.0;
                p.perspective.render = false;
                p.distortion.amount = 0.0;
                p.crop.enabled = false;
                p.resize.enabled = false;
            }
            try_bind_dcp_exact(c, p);
            set_icm_params(p);

            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, -10.0, 45.0, 5.0, 5.0 };
            p.rgbCurves.rcurve = { 2.0, 0.25, 0.5, 0.75, 5.0, 2.0, 0.0, 0.0 };
            p.rgbCurves.enabled = true;
            const int iso = c.ii->getMetaData()->getISOSpeed();
            const double fnum = c.ii->getMetaData()->getFNumber();

            // 读取 Flash（用文件名最稳妥）
            const Glib::ustring fname = c.ii->getMetaData()->getFileName();
            const int flashVal = read_flash_value(fname);
            
            if ((c.ii->getMetaData()->getExpComp() > 1.0) || (iso == 1000 && approx(fnum, 5.0))) {
                p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            }
            use_fast_demosaic(p);
            set_dirpyr_denoise(p);
        },
        100
    );

    // 规则 1.5：EOS 5D Mark IV（新增 EXIF 裁边，保持你原有色彩/曲线）
    _model_rules.emplace_back(
        [](const DecodeCtx& c){ return ieq(c.model, "EOS 5D Mark IV"); },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            // 先应用 EXIF/MakerNote 裁边（Canon SensorInfo）
            // {
            //     const auto fname = c.fname;
            //     CropBox cb = read_canon_crop_from_exif(fname);
            //     if (cb.ok) {
            //         int sensorW=0, sensorH=0;
            //         get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
            //         if (sensorW > 0 && sensorH > 0) {
            //             int dx,dy,dw,dh, dispFullW,dispFullH;
            //             map_sensor_to_display_roi(ori, sensorW, sensorH,
            //                                       cb.x,cb.y,cb.w,cb.h,
            //                                       dx,dy,dw,dh, dispFullW,dispFullH);
            //             sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

            //             p.resize.enabled = false;
            //             p.crop.enabled  = true;
            //             p.crop.fixratio = false;
            //             p.crop.x = dx - 4; p.crop.y = dy - 4; p.crop.w = dw; p.crop.h = dh;
            //     } 
            //     }
            // }

            // 你原来的 5D4 色彩/曲线逻辑保持不变  4480, 6720     now = 4494  6736
            disable_lens_all(p);
            try_bind_dcp_exact(c, p);
            set_icm_params(p);

            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 0.0, 35.0, 0.0, -10.0 };
            if (c.ii->getMetaData()->getExpComp() > 0.0) {
                p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            }
            if (c.ii->getMetaData()->getISOSpeed() == 50)
            {
                p.toneCurve.expcomp = -0.8;
            }
            use_fast_demosaic(p);
//             p.hsvequalizer.enabled = true;
//             p.hsvequalizer.scurve = { 1.0,0.0, 0.5,
// 0.330551, 0.35,
// 0.00972447, 0.688979,
// 0.35, 0.35,
// 0.0858995, 0.690815,
// 0.35, 0.35,
// 0.166667,0.5,
// 0.35 ,0.35,
// 0.333333, 0.5,
// 0.35, 0.35,
// 0.5,0.5,
// 0.35, 0.35,
// 0.666667, 0.5,
// 0.35, 0.35,
// 0.833333, 0.5,
// 0.35,0.35};
            set_dirpyr_denoise(p);
        },
        99
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){ return ieq(c.model, "EOS 5D Mark III"); },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            // SensorInfo 坐标相对完整传感器。先扣除解码时已移除的边距，再转到显示方向。
            auto* source = dynamic_cast<rtengine::RawImageSource*>(c.ii->getImageSource());
            const auto* raw = source ? source->activeRawImage() : nullptr;
            const auto cb = read_canon_crop_from_exif(c.fname);
            if (raw && cb.ok && cb.w <= raw->get_width() && cb.h <= raw->get_height()) {
                int x, y, w, h, displayW, displayH;
                map_sensor_to_display_roi(read_exif_orientation(c.fname), raw->get_width(), raw->get_height(),
                                          cb.x - raw->sensorLeftMargin(), cb.y - raw->sensorTopMargin(), cb.w, cb.h,
                                          x, y, w, h, displayW, displayH);
                const int border = p.raw.bayersensor.border;
                p.resize.enabled = false;
                p.crop.enabled = true;
                p.crop.fixratio = false;
                p.crop.x = std::max(0, x - border);
                p.crop.y = std::max(0, y - border);
                p.crop.w = w;
                p.crop.h = h;
            }
            // 你原来的 5D4 色彩/曲线逻辑保持不变  4480, 6720     now = 4494  6736
            disable_lens_all(p);
            try_bind_dcp_exact(c, p);
            set_icm_params(p);
            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, -1.0, 30.0, -15, -10.0 };
            // if (c.ii->getMetaData()->getExpComp() > 0.0) {
            //     // p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            // }
            const int iso = c.ii->getMetaData()->getISOSpeed();
            const double fnum = c.ii->getMetaData()->getFNumber();

            // 读取 Flash（用文件名最稳妥）
            const Glib::ustring fname = c.ii->getMetaData()->getFileName();
            const int flashVal = read_flash_value(fname);
            // const double shutter_speed = c.ii->getMetaData()->getShutterSpeed();
            std::cout << "getISOSpeed = " << c.ii->getMetaData()->getISOSpeed() << " getFNumber = " << c.ii->getMetaData()->getFNumber() << " getShutterSpeed = " << c.ii->getMetaData()->getShutterSpeed()<< "flashVal = " << flashVal << std::endl;

             if ((iso == 1250 && approx(fnum, 3.5) && flashVal == 16))
            {
                p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.1;
            }
            use_fast_demosaic(p);
            set_dirpyr_denoise(p);
        },
        98
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){ return ieq(c.model, "EOS R6"); },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            disable_lens_all(p);
            try_bind_dcp_exact(c, p);
            set_icm_params(p);

            // 1) RAW阶段不要加额外边界
            p.raw.bayersensor.border = 0;              // 关键：禁止再吃安全边
            // 某些版本还会有自动去黑边/安全边开关（如果你分支里有）：

            // 2) 关所有可能缩边的几何
            p.rotate.degree = 0.0;
            p.perspective.render = false;
            p.distortion.amount = 0.0;                 // 镜头畸变关闭
            p.vignetting.amount = 0.0;                 // 暗角校正通常不裁边，但一起关更保险
            p.resize.enabled = false;                  // 确保没有隐式缩放

            // 3) 去马赛克用“最不挑边”的设置
            p.raw.bayersensor.method = RAWParams::BayerSensor::getMethodString(
                RAWParams::BayerSensor::Method::AMAZE);
            p.raw.bayersensor.ccSteps = 0;
            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, -30.0, 30.0, -20.0, 0.0 };
            set_dirpyr_denoise(p);
            use_fast_demosaic(p);
            const int iso = c.ii->getMetaData()->getISOSpeed();
            const double fnum = c.ii->getMetaData()->getFNumber();
            const double shutter_speed = c.ii->getMetaData()->getShutterSpeed();
            
            std::cout << "getISOSpeed = " << c.ii->getMetaData()->getISOSpeed() << " getFNumber = " << c.ii->getMetaData()->getFNumber() << " getShutterSpeed = " << c.ii->getMetaData()->getShutterSpeed() << std::endl;

             if ((iso == 400 && approx(fnum, 6.3)) || (iso == 320 && approx(shutter_speed, 0.005))|| (iso == 800 && approx(fnum, 2.0) && approx(shutter_speed, 0.00625))
                || (iso == 200 && approx(fnum, 8.0) && approx(shutter_speed, 0.00625)) || (iso == 250 && approx(fnum, 2.5) && approx(shutter_speed, 0.01)) || (iso == 200 && approx(fnum, 4.0) && approx(shutter_speed, 0.00625)))
            {
                p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.1;
            }
        },
        97
    );

    // 规则 2：ILCE-7M4（完整保留 ycbcr 与非 ycbcr 双分支）
    _model_rules.emplace_back(
        [](const DecodeCtx& c){
            return ieq(c.model, "ILCE-7M4");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            // dump_exiv2_all_keys(c.fname, /*contains=*/nullptr, /*onlyCanon=*/false);
            if (is_sony_ycbcr(c.fname)) {
                const auto fname = c.fname;

                // CropBox cb = read_crop_from_exif(fname);
                CropBox cb = read_7m4_crop_from_exif(fname);
                if (!cb.ok) {
                    std::fprintf(stderr,"7m4 [EXIF-Crop] none\n");
                } else {
                    int sensorW=0, sensorH=0;
                    infer_7m4_full_wh_from_exif_extents(fname, c.ii, sensorW, sensorH);
                    sanitize_7m4_crop_even_align(cb.x, cb.y, cb.w, cb.h, sensorW, sensorH);

                    // 3) 读 EXIF 方向
                    const int ori = read_exif_orientation(fname);

                    // 4) 拿“显示画布的真实全尺寸”（优先 LibRaw 的 sizes，再按 ori 交换）
                    int dispFullW = 0, dispFullH = 0;
                    try {
                        // LibRaw raw;
                        std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                        if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                            const auto& s = raw_ptr->imgdata.sizes; // 活动区尺寸（未旋转）
                            if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                                dispFullW = s.height;
                                dispFullH = s.width; 
                            } else {
                                dispFullW = s.width;
                                dispFullH = s.height;
                            }
                            raw_ptr->recycle();
                        }
                    } catch (...) {}
                    if (dispFullW <= 0 || dispFullH <= 0) {
                        // 回退用传感器整图尺寸推估（再按 ori 交换）
                        if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                            dispFullW = sensorH;
                            dispFullH = sensorW;
                        } else {
                            dispFullW = sensorW;
                            dispFullH = sensorH;
                        }
                    }

                    // 5) 把 sensor-space 的裁剪框映射到 display-space
                    int dx=0, dy=0, dw=0, dh=0, tmpW=0, tmpH=0;
                    map_sensor_to_display_roi(ori, sensorW, sensorH, cb.x, cb.y, cb.w, cb.h,
                                            dx,  dy,  dw,  dh,  tmpW,  tmpH);

                    // 6) 用“真实显示画布尺寸”做一次相交 + 偶数对齐，避免被后续流程再次裁掉
                    sanitize_crop_even_align(dx, dy, dw, dh, dispFullW, dispFullH);

                    // 7) 写入 p.crop（注意：这是显示坐标）
                    p.resize.enabled = false;     // 关键：避免额外缩放引发再次截断
                    p.crop.enabled   = true;
                    p.crop.fixratio  = false;
                    p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;
                }

                disable_lens_all(p);
                p.raw.bayersensor.border = 0;
                use_fast_demosaic(p);
                p.rotate.degree = 0.0;
                p.perspective.render = false;
                p.distortion.amount = 0.0;

                try_bind_dcp_exact(c, p);
                std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());
                // RawImageSource now removes the baked component of Camera WB.
                p.icm.toneCurve = true;
                p.icm.applyHueSatMap = true;
                p.icm.applyLookTable = true;
                p.icm.applyBaselineExposureOffset = true;
                p.icm.workingProfile = "ProPhoto";
                p.icm.outputProfile  = "sRGB";

                p.toneCurve.histmatching     = false;
                p.toneCurve.fromHistMatching = false;
                p.toneCurve.curveMode  = ToneCurveMode::FILMLIKE;
                p.toneCurve.curveMode2  = ToneCurveMode::FILMLIKE;
                p.toneCurve.hrenabled  = true;
                p.toneCurve.method     = "ColorPropagation";
                p.toneCurve.curve = { 2.0, 0.238327, 0.535019, 0.824903, 0.0, 100.0, 50.0, -100.0 };
                p.toneCurve.curve2 = { 2.0, 0.25, 0.488327, 0.757782, 55.0, 16.0, 38.0, -20.0 };
                set_dirpyr_denoise(p);

            } else 
            {
                // CropBox cb = read_crop_from_exif(fname);
                CropBox cb = read_7m4_crop_from_exif(c.fname);
                if (!cb.ok) {
                    std::fprintf(stderr,"[EXIF-Crop] none\n");
                } else {
                    // 1) 取“传感器坐标”的整图尺寸（EXIF外接边界 -> LibRaw -> metadata 兜底）
                          int sensorW=0, sensorH=0;
                        get_7m4_sensor_full_wh_robust(c.fname, c.ii, sensorW, sensorH); // 见前文提供的实现
                        if (sensorW <= 0 || sensorH <= 0) {
                            std::fprintf(stderr,"[EXIF-Crop] full(sensor) unknown, skip\n");
                        }

                        // 2) 读取 Orientation（只读一次，保持一致）
                        const int ori = read_exif_orientation(c.fname);

                        // 3) 将“传感器坐标”裁剪框映射到“显示坐标”
                        int dx,dy,dw,dh, dispFullW, dispFullH;
                        map_sensor_to_display_roi(ori, sensorW, sensorH,
                                                cb.x,cb.y,cb.w,cb.h,
                                                dx,dy,dw,dh, dispFullW,dispFullH); // 见前文提供的实现

                        // 4) 只在“显示坐标”做边界钳制（不要再在传感器坐标里做偶数对齐了）
                        auto clip_display = [](int& x,int& y,int& w,int& h,int W,int H){
                            if (x < 0) x = 0;
                            if (y < 0) y = 0;
                            if (w < 1) w = 1; 
                            if (h < 1) h = 1;
                            if (x + w > W) w = W - x;
                            if (y + h > H) h = H - y;
                        };
                        clip_display(dx,dy,dw,dh, dispFullW,dispFullH);
                        int libW = 0, libH = 0;
                        try {
                            std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                            if (check_libraw_open(raw_ptr, c.fname) == LIBRAW_SUCCESS) {
                                const auto& s = raw_ptr->imgdata.sizes;
                                // s.width/s.height 是“有效区”，未旋转
                                if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                                    libW = s.height;
                                    libH = s.width;
                                } else {
                                    libW = s.width;
                                    libH = s.height;
                                }
                                raw_ptr->recycle();
                            }
                        } catch(...) {}
                        // B) 用“真实画布”吸收你的 ROI（先平移，后再缩；不要做偶数对齐）
                        auto fit_inside = [](int& x,int& y,int& w,int& h,int W,int H){
                            // 右边越界 -> 先向左平移，不够再减宽
                            int overR = (x + w) - W;
                            if (overR > 0) {
                                int shift = std::min(x, overR);
                                x -= shift;
                                overR -= shift;
                                if (overR > 0) w -= overR;
                            }
                            // 下边越界 -> 先向上平移，不够再减高
                            int overB = (y + h) - H;
                            if (overB > 0) {
                                int shift = std::min(y, overB);
                                y -= shift;
                                overB -= shift;
                                if (overB > 0) h -= overB;
                            }
                            // 左/上越界的兜底（极少见）
                            if (x < 0) { w += x; x = 0; }
                            if (y < 0) { h += y; y = 0; }
                            if (x + w > W) w = W - x;
                            if (y + h > H) h = H - y;
                            if (w < 1) w = 1;
                            if (h < 1) h = 1;
                        };

                        if (libW > 0 && libH > 0) {
                            fit_inside(dx,dy,dw,dh, libW,libH);
                        } else {
                            // 拿不到 LibRaw，就退回你已有的 dispFullW/dispFullH
                            fit_inside(dx,dy,dw,dh, dispFullW,dispFullH);
                        }

                        // 然后再写入 p.crop（保持你原来的写法）
                        p.resize.enabled = false;
                        p.crop.enabled   = true;
                        p.crop.fixratio  = false;
                        p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;
                        if (ori == 6 || ori == 8) { // 竖图
                            p.crop.y = dy + 8;  // 竖图加上偏移

                            if (dw == 3072 || dw == 2592)
                            {
                                if (dw == 3072 && dx == 8)
                                {
                                    /* code */
                                    p.crop.x = 30;
                                }
                                
                               p.crop.y = dy + 84; 
                            }
                        } else { // 横图或其他方向
                            p.crop.y = dy;  // 无偏移
                        }
                    }
                disable_lens_all(p);
                p.raw.bayersensor.border = 0;
                use_fast_demosaic(p);
                p.rotate.degree = 0.0;
                p.perspective.render = false;
                p.distortion.amount = 0.0;

                try_bind_dcp_exact(c, p);
                // std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());

                p.icm.toneCurve = true;
                p.icm.applyHueSatMap = true;
                p.icm.applyLookTable = true;
                p.icm.applyBaselineExposureOffset = true;
                p.icm.workingProfile = "ProPhoto";
                p.icm.outputProfile  = "sRGB";

                p.toneCurve.histmatching     = false;
                p.toneCurve.fromHistMatching = false;
                p.toneCurve.curveMode  = ToneCurveMode::FILMLIKE;
                p.toneCurve.hrenabled  = true;
                p.toneCurve.method     = "ColorPropagation";
                // p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 0.0, 35.0, 10.0, -30.0 };
                p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 0.0, 45.0, 0.0, -1.0 };
                const int iso = c.ii->getMetaData()->getISOSpeed();
                if (iso ==  50 || iso == 64)
                {
                    if (c.ii->getMetaData()->getExpComp() > 0.0)
                    {
                        p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() - (1.0 + c.ii->getMetaData()->getExpComp());
                    } else 
                    {
                        p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() - 1.0;
                    }
                    
                }
                set_dirpyr_denoise(p);
            }
        },
        91
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "EOS 6D");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
             // 先应用 EXIF/MakerNote 裁边（Canon SensorInfo）
            {
                const auto fname = c.fname;
                // dump_exiv2_all_keys(fname, /*contains=*/nullptr, /*onlyCanon=*/false);
            // dump_ci_window_file(c.fname, /*start=*/120, /*count=*/80);
                CropBox cb = read_canon6d_crop_from_exif(fname);
                if (cb.ok) {
                    int sensorW=0, sensorH=0;
                    get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
                    if (sensorW > 0 && sensorH > 0) {
                        // const int ori = read_exif_orientation(fname);
                        const int ori = read_orientation_canon_only(fname, c.model);
                        int dx,dy,dw,dh, dispFullW,dispFullH;
                        map_sensor_to_display_roi(ori, sensorW, sensorH,
                                                  cb.x,cb.y,cb.w,cb.h,
                                                  dx,dy,dw,dh, dispFullW,dispFullH);
                        sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                        p.resize.enabled = false;
                        p.crop.enabled  = true;
                        p.crop.fixratio = false;
                        p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;
                }  
                }
            }
            disable_lens_all(p);
            try_bind_dcp_exact(c, p);
            set_icm_params(p);

            p.raw.bayersensor.border = 0;
            p.rotate.degree = 0.0;
            p.perspective.render = false;
            p.distortion.amount = 0.0;                 // 镜头畸变关闭
            p.vignetting.amount = 0.0;                 // 暗角校正通常不裁边，但一起关更保险
            p.resize.enabled = false;                  // 确保没有隐式缩放

            // 3) 去马赛克用“最不挑边”的设置
            p.raw.bayersensor.method = RAWParams::BayerSensor::getMethodString(
                RAWParams::BayerSensor::Method::AMAZE);
            p.raw.bayersensor.ccSteps = 0;
            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 0.0, 30.0, 5.0, -25.0 };
            set_dirpyr_denoise(p);
            // const int iso = c.ii->getMetaData()->getISOSpeed();
            // const double fnum = c.ii->getMetaData()->getFNumber();
            // const double shutter_speed = c.ii->getMetaData()->getShutterSpeed();
            
            // std::cout << "getISOSpeed = " << c.ii->getMetaData()->getISOSpeed() << " getFNumber = " << c.ii->getMetaData()->getFNumber() << " getShutterSpeed = " << c.ii->getMetaData()->getShutterSpeed() << std::endl;

            //  if ((iso == 400 && approx(fnum, 6.3)) || (iso == 320 && approx(shutter_speed, 0.005))|| (iso == 800 && approx(fnum, 2.0) && approx(shutter_speed, 0.00625))
            //     || (iso == 200 && approx(fnum, 8.0) && approx(shutter_speed, 0.00625)) || (iso == 250 && approx(fnum, 2.5) && approx(shutter_speed, 0.01)))
            // {

            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.1;
            // }
        },
        80
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "EOS 6D Mark II");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
             // 先应用 EXIF/MakerNote 裁边（Canon SensorInfo）
            {
                const auto fname = c.fname;
                // dump_ci_window_file(c.fname, /*start=*/120, /*count=*/80);
                CropBox cb = read_canon6d_crop_from_exif(fname);
                if (cb.ok) {
                    int sensorW=0, sensorH=0;
                    get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
                    if (sensorW > 0 && sensorH > 0) {
                        // const int ori = read_exif_orientation(fname);
                        const int ori = read_orientation_canon_only(fname, c.model);
                        int dx,dy,dw,dh, dispFullW,dispFullH;
                        map_sensor_to_display_roi(ori, sensorW, sensorH,
                                                  cb.x,cb.y,cb.w,cb.h,
                                                  dx,dy,dw,dh, dispFullW,dispFullH);
                        sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                        p.resize.enabled = false;
                        p.crop.enabled  = true;
                        p.crop.fixratio = false;
                        p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;
                } 
                } 
            }
            disable_lens_all(p);
            
            try_bind_dcp_exact(c, p);
            set_icm_params(p);

            p.raw.bayersensor.border = 0;
            p.rotate.degree = 0.0;
            p.perspective.render = false;
            p.distortion.amount = 0.0;                 // 镜头畸变关闭
            p.vignetting.amount = 0.0;                 // 暗角校正通常不裁边，但一起关更保险
            p.resize.enabled = false;                  // 确保没有隐式缩放

            // 3) 去马赛克用“最不挑边”的设置
            p.raw.bayersensor.method = RAWParams::BayerSensor::getMethodString(
                RAWParams::BayerSensor::Method::AMAZE);
            p.raw.bayersensor.ccSteps = 0;
            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 30.0, 35.0, 20.0, -20.0 };
            set_dirpyr_denoise(p);
            // const int iso = c.ii->getMetaData()->getISOSpeed();
            // const double fnum = c.ii->getMetaData()->getFNumber();
            // const double shutter_speed = c.ii->getMetaData()->getShutterSpeed();
            
            // std::cout << "getISOSpeed = " << c.ii->getMetaData()->getISOSpeed() << " getFNumber = " << c.ii->getMetaData()->getFNumber() << " getShutterSpeed = " << c.ii->getMetaData()->getShutterSpeed() << std::endl;

            //  if ((iso == 400 && approx(fnum, 6.3)) || (iso == 320 && approx(shutter_speed, 0.005))|| (iso == 800 && approx(fnum, 2.0) && approx(shutter_speed, 0.00625))
            //     || (iso == 200 && approx(fnum, 8.0) && approx(shutter_speed, 0.00625)) || (iso == 250 && approx(fnum, 2.5) && approx(shutter_speed, 0.01)))
            // {

            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.1;
            // }
        },
        89
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "EOS R5");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
             // 先应用 EXIF/MakerNote 裁边（Canon SensorInfo）
            {
                const auto fname = c.fname;
                CropBox cb = read_canon6d_crop_from_exif(fname);
                if (cb.ok) {
                    int sensorW=0, sensorH=0;
                    get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
                    if (sensorW > 0 && sensorH > 0) {
                        const int ori = read_exif_orientation(fname);
                        int dx,dy,dw,dh, dispFullW,dispFullH;
                        map_sensor_to_display_roi(ori, sensorW, sensorH,
                                                  cb.x,cb.y,cb.w,cb.h,
                                                  dx,dy,dw,dh, dispFullW,dispFullH);
                        sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                        p.resize.enabled = false;
                        p.crop.enabled  = true;
                        p.crop.fixratio = false;
                        p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;

                }  
                } 
            }
            disable_lens_all(p);
            try_bind_dcp_exact(c, p);
            set_icm_params(p);

            p.raw.bayersensor.border = 0;
            p.rotate.degree = 0.0;
            p.perspective.render = false;
            p.distortion.amount = 0.0;                 // 镜头畸变关闭
            p.vignetting.amount = 0.0;                 // 暗角校正通常不裁边，但一起关更保险
            p.resize.enabled = false;                  // 确保没有隐式缩放

            // 3) 去马赛克用“最不挑边”的设置
            p.raw.bayersensor.method = RAWParams::BayerSensor::getMethodString(
                RAWParams::BayerSensor::Method::AMAZE);
            p.raw.bayersensor.ccSteps = 0;
            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 20.0, 35.0, 15.0, -15.0 };
            set_dirpyr_denoise(p);
            // const int iso = c.ii->getMetaData()->getISOSpeed();
            // const double fnum = c.ii->getMetaData()->getFNumber();
            // const double shutter_speed = c.ii->getMetaData()->getShutterSpeed();
            
            // std::cout << "getISOSpeed = " << c.ii->getMetaData()->getISOSpeed() << " getFNumber = " << c.ii->getMetaData()->getFNumber() << " getShutterSpeed = " << c.ii->getMetaData()->getShutterSpeed() << std::endl;

            //  if ((iso == 400 && approx(fnum, 6.3)) || (iso == 320 && approx(shutter_speed, 0.005))|| (iso == 800 && approx(fnum, 2.0) && approx(shutter_speed, 0.00625))
            //     || (iso == 200 && approx(fnum, 8.0) && approx(shutter_speed, 0.00625)) || (iso == 250 && approx(fnum, 2.5) && approx(shutter_speed, 0.01)))
            // {

            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.1;
            // }
        },
        88
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "EOS R8");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
             disable_lens_all(p);
            int full_w=0, full_h=0; c.ii->getMetaData()->getDimensions(full_w, full_h);
            if (is_non_ff_by_full_wh(full_w, full_h)) {
                p.raw.bayersensor.border = 0;
                p.resize.enabled = false;
                p.rotate.degree = 0.0;
                p.perspective.render = false;
                p.distortion.amount = 0.0;
                p.crop.enabled = false;
                p.resize.enabled = false;
            }
            try_bind_dcp_exact(c, p);
            set_icm_params(p);

            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 0.0, 35.0, 10.0, -30.0 };
            // if (c.ii->getMetaData()->getExpComp() > 0.0) {
            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            // }
            set_dirpyr_denoise(p);
        },
        87
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "Z 6 2");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            const auto fname = c.fname;
            // dump_exiv2_all_keys(fname, /*contains=*/nullptr, /*onlyCanon=*/false);
            // disable_lens_all(p);
            //  const auto fname = c.fname;

        // 1) 读取 Nikon CropArea
        CropBox cb = read_nikon_crop_from_exif(fname);
        if (cb.ok) {
            // 2) 取“传感器坐标”的整图尺寸（先 EXIF/Union，再必要时回退 LibRaw）
            int sensorW = 0, sensorH = 0;
            get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
            if (sensorW <= 0 || sensorH <= 0) {
                libraw_get_full_wh(fname, sensorW, sensorH);
            }
            if (sensorW > 0 && sensorH > 0) {
                // 3) 读取 EXIF 方向并把传感器坐标映射到显示坐标
                const int ori = read_exif_orientation(fname);
                int dx,dy,dw,dh, dispFullW,dispFullH;
                map_nikon_sensor_to_display_roi(ori, sensorW, sensorH,
                                          cb.x,cb.y,cb.w,cb.h,
                                          dx,dy,dw,dh, dispFullW,dispFullH);
                // 4) 显示坐标下裁剪框的边界钳制 + Bayer 偶数对齐
                // sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 用“真实显示画布”（LibRaw 有效区，按方向交换宽高）把 ROI 吸进去，避免后续被裁成方形
               int libW = 0, libH = 0;
               try {
                //    LibRaw raw;
                    std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                   if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                       const auto& s = raw_ptr->imgdata.sizes; // 未旋转有效区
                       if (ori == 6 || ori == 8 || ori == 5 || ori == 7) { libW = s.height; libH = s.width; }
                       else                                                { libW = s.width;  libH = s.height; }
                       raw_ptr->recycle();
                   }
               } catch (...) {}
               auto fit_inside = [](int& x,int& y,int& w,int& h,int W,int H){
                   // 保持中心点，尽量只缩 w/h
                    int cx = x + w/2;
                    int cy = y + h/2;

                    w = std::min(w, W);
                    h = std::min(h, H);

                    x = clampi(cx - w/2, 0, W - w);
                    y = clampi(cy - h/2, 0, H - h);
               };
               if (libW > 0 && libH > 0) fit_inside(dx,dy,dw,dh, libW, libH);
               else                      fit_inside(dx,dy,dw,dh, dispFullW, dispFullH);
               // 最后再做一次偶数对齐，避免 CFA 半像素
               sanitize_nikon_crop_even_align_neutral(dx,dy,dw,dh, (libW>0?libW:dispFullW), (libH>0?libH:dispFullH));
                // 5) 写入裁剪参数（注意关闭 resize 避免“再缩一次”）
                p.resize.enabled = false;
                p.crop.enabled   = true;
                p.crop.fixratio  = false;
                p.crop.x = dx - 4; p.crop.y = dy - 4; p.crop.w = dw; p.crop.h = dh;
            }
        }
            try_bind_dcp_exact(c, p);
            // std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());

            // p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::LENSFUNAUTOMATCH;
            // p.lensProf.useDist = true; 
            // p.lensProf.useVign = false; 
            // p.lensProf.useCA   = false;
            disable_lens_all(p);
            set_icm_params(p);

            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 25.0, 25.0, 10.0, -25.0 };
            // if (c.ii->getMetaData()->getExpComp() > 0.0) {
            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            // }
            set_dirpyr_denoise(p);
        },
        86
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
            return ieq(c.model, "ILCE-7M3");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
                        if (is_sony_ycbcr(c.fname)) {
                const auto fname = c.fname;

                // CropBox cb = read_crop_from_exif(fname);
                CropBox cb = read_7m4_crop_from_exif(fname);
                if (!cb.ok) {
                    // std::fprintf(stderr,"[EXIF-Crop] none\n");
                } else {
                    int sensorW=0, sensorH=0;
                    infer_7m4_full_wh_from_exif_extents(fname, c.ii, sensorW, sensorH);
                    sanitize_7m4_crop_even_align(cb.x, cb.y, cb.w, cb.h, sensorW, sensorH);

                    // 3) 读 EXIF 方向
                    const int ori = read_exif_orientation(fname);

                    // 4) 拿“显示画布的真实全尺寸”（优先 LibRaw 的 sizes，再按 ori 交换）
                    int dispFullW = 0, dispFullH = 0;
                    try {
                        // LibRaw raw;
                        std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                        if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                            const auto& s = raw_ptr->imgdata.sizes; // 活动区尺寸（未旋转）
                            if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                                dispFullW = s.height;
                                dispFullH = s.width; 
                            } else {
                                dispFullW = s.width;
                                dispFullH = s.height;
                            }
                            raw_ptr->recycle();
                        }
                    } catch (...) {}
                    if (dispFullW <= 0 || dispFullH <= 0) {
                        // 回退用传感器整图尺寸推估（再按 ori 交换）
                        if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                            dispFullW = sensorH;
                            dispFullH = sensorW;
                        } else {
                            dispFullW = sensorW;
                            dispFullH = sensorH;
                        }
                    }

                    // 5) 把 sensor-space 的裁剪框映射到 display-space
                    int dx=0, dy=0, dw=0, dh=0, tmpW=0, tmpH=0;
                    map_sensor_to_display_roi(ori, sensorW, sensorH, cb.x, cb.y, cb.w, cb.h,
                                            dx,  dy,  dw,  dh,  tmpW,  tmpH);

                    // 6) 用“真实显示画布尺寸”做一次相交 + 偶数对齐，避免被后续流程再次裁掉
                    sanitize_crop_even_align(dx, dy, dw, dh, dispFullW, dispFullH);

                    // 7) 写入 p.crop（注意：这是显示坐标）
                    p.resize.enabled = false;     // 关键：避免额外缩放引发再次截断
                    p.crop.enabled   = true;
                    p.crop.fixratio  = false;
                    p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;
                }

                disable_lens_all(p);
                p.raw.bayersensor.border = 0;
                use_fast_demosaic(p);
                p.rotate.degree = 0.0;
                p.perspective.render = false;
                p.distortion.amount = 0.0;

                try_bind_dcp_exact(c, p);
                p.icm.toneCurve = true;
                p.icm.applyHueSatMap = true;
                p.icm.applyLookTable = true;
                p.icm.applyBaselineExposureOffset = true;
                p.icm.workingProfile = "ProPhoto";
                p.icm.outputProfile  = "sRGB";

                p.toneCurve.histmatching     = false;
                p.toneCurve.fromHistMatching = false;
                p.toneCurve.curveMode  = ToneCurveMode::FILMLIKE;
                p.toneCurve.curveMode2  = ToneCurveMode::FILMLIKE;
                p.toneCurve.hrenabled  = true;
                p.toneCurve.method     = "ColorPropagation";
                p.toneCurve.curve = { 2.0, 0.238327, 0.535019, 0.824903, 0.0, 100.0, 50.0, -100.0 };
                p.toneCurve.curve2 = { 2.0, 0.25, 0.488327, 0.757782, 55.0, 16.0, 38.0, -20.0 };
                set_dirpyr_denoise(p);

            } else 
            {
                const auto fname = c.fname;

                // CropBox cb = read_crop_from_exif(fname);
                CropBox cb = read_7m4_crop_from_exif(fname);
                if (!cb.ok) {
                    // std::fprintf(stderr,"[EXIF-Crop] none\n");
                } else {

                    // 1) 取“传感器坐标”的整图尺寸（EXIF外接边界 -> LibRaw -> metadata 兜底）
                          int sensorW=0, sensorH=0;
                        get_7m4_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH); // 见前文提供的实现
                        if (sensorW <= 0 || sensorH <= 0) {
                            // std::fprintf(stderr,"[EXIF-Crop] full(sensor) unknown, skip\n");
                        }

                        // 2) 读取 Orientation（只读一次，保持一致）
                        const int ori = read_exif_orientation(fname);

                        // 3) 将“传感器坐标”裁剪框映射到“显示坐标”
                        int dx,dy,dw,dh, dispFullW, dispFullH;
                        map_sensor_to_display_roi(ori, sensorW, sensorH,
                                                cb.x,cb.y,cb.w,cb.h,
                                                dx,dy,dw,dh, dispFullW,dispFullH); // 见前文提供的实现

                        // 4) 只在“显示坐标”做边界钳制（不要再在传感器坐标里做偶数对齐了）
                        auto clip_display = [](int& x,int& y,int& w,int& h,int W,int H) {
                            if (x < 0) x = 0; 
                            if (y < 0) y = 0;
                            if (w < 1) w = 1; 
                            if (h < 1) h = 1;
                            if (x + w > W) w = W - x;
                            if (y + h > H) h = H - y;
                        };
                        clip_display(dx,dy,dw,dh, dispFullW,dispFullH);

                        int libW = 0, libH = 0;
                        try {
                            // LibRaw raw;
                            std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                            if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                                const auto& s = raw_ptr->imgdata.sizes;
                                // s.width/s.height 是“有效区”，未旋转
                                if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                                    libW = s.height;
                                    libH = s.width;
                                } else {
                                    libW = s.width;
                                    libH = s.height;
                                }
                                raw_ptr->recycle();
                            }
                        } catch(...) {}

                        // B) 用“真实画布”吸收你的 ROI（先平移，后再缩；不要做偶数对齐）
                        auto fit_inside = [](int& x,int& y,int& w,int& h,int W,int H){
                            // 右边越界 -> 先向左平移，不够再减宽
                            int overR = (x + w) - W;
                            if (overR > 0) {
                                int shift = std::min(x, overR);
                                x -= shift;
                                overR -= shift;
                                if (overR > 0) w -= overR;
                            }
                            // 下边越界 -> 先向上平移，不够再减高
                            int overB = (y + h) - H;
                            if (overB > 0) {
                                int shift = std::min(y, overB);
                                y -= shift;
                                overB -= shift;
                                if (overB > 0) h -= overB;
                            }
                            // 左/上越界的兜底（极少见）
                            if (x < 0) { w += x; x = 0; }
                            if (y < 0) { h += y; y = 0; }
                            if (x + w > W) w = W - x;
                            if (y + h > H) h = H - y;
                            if (w < 1) w = 1;
                            if (h < 1) h = 1;
                        };

                        if (libW > 0 && libH > 0) {
                            fit_inside(dx,dy,dw,dh, libW,libH);
                        } else {
                            // 拿不到 LibRaw，就退回你已有的 dispFullW/dispFullH
                            fit_inside(dx,dy,dw,dh, dispFullW,dispFullH);
                        }

                        // 然后再写入 p.crop（保持你原来的写法）
                        p.resize.enabled = false;
                        p.crop.enabled   = true;
                        p.crop.fixratio  = false;
                        // 根据方向判断是否是竖图，并在竖图上加偏移
                        if (ori == 6 || ori == 8) { // 竖图
                            p.crop.y = dy + 12;  // 竖图加上偏移
                        } else { // 横图或其他方向
                            p.crop.y = dy;  // 无偏移
                        }

                        p.crop.x = dx; 
                        p.crop.w = dw; 
                        p.crop.h = dh;
                }
                disable_lens_all(p);
                p.raw.bayersensor.border = 0;
                use_fast_demosaic(p);
                p.rotate.degree = 0.0;
                p.perspective.render = false;
                p.distortion.amount = 0.0;

                try_bind_dcp_exact(c, p);
                // std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());

                p.icm.toneCurve = true;
                p.icm.applyHueSatMap = true;
                p.icm.applyLookTable = true;
                p.icm.applyBaselineExposureOffset = true;
                p.icm.workingProfile = "ProPhoto";
                p.icm.outputProfile  = "sRGB";

                p.toneCurve.histmatching     = false;
                p.toneCurve.fromHistMatching = false;
                p.toneCurve.curveMode  = ToneCurveMode::FILMLIKE;
                p.toneCurve.hrenabled  = true;
                p.toneCurve.method     = "ColorPropagation";
                p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 20.0, 30.0, 15.0, -30.0 };
                const int iso = c.ii->getMetaData()->getISOSpeed();
                const double fnum = c.ii->getMetaData()->getFNumber();
                // std::cout << "iso = " << iso << " fnum = " << fnum << " shutter_speed = " << shutter_speed << " flashVal = " << flashVal << std::endl;
                if (approx(fnum, 4.0) && iso == 80) {
                    p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() - 1.0;
                }
                set_dirpyr_denoise(p);
            }
        },
        85
    );
  
    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "EOS RP");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
             // 先应用 EXIF/MakerNote 裁边（Canon SensorInfo）
           {
                const auto fname = c.fname;
                CropBox cb = read_canon6d_crop_from_exif(fname);
                if (cb.ok) {
                    int sensorW=0, sensorH=0;
                    get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
                    if (sensorW > 0 && sensorH > 0) {
                        const int ori = read_exif_orientation(fname);
                        int dx,dy,dw,dh, dispFullW,dispFullH;
                        map_sensor_to_display_roi(ori, sensorW, sensorH,
                                                  cb.x,cb.y,cb.w,cb.h,
                                                  dx,dy,dw,dh, dispFullW,dispFullH);
                        sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                        p.resize.enabled = false;
                        p.crop.enabled  = true;
                        p.crop.fixratio = false;
                        p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;
                    }
                }
            }
            disable_lens_all(p);
            
            try_bind_dcp_exact(c, p);
            set_icm_params(p);

            p.raw.bayersensor.border = 0;
            p.rotate.degree = 0.0;
            p.perspective.render = false;
            p.distortion.amount = 0.0;                 // 镜头畸变关闭
            p.vignetting.amount = 0.0;                 // 暗角校正通常不裁边，但一起关更保险
            p.resize.enabled = false;                  // 确保没有隐式缩放

            // 3) 去马赛克用“最不挑边”的设置
            p.raw.bayersensor.method = RAWParams::BayerSensor::getMethodString(
                RAWParams::BayerSensor::Method::AMAZE);
            p.raw.bayersensor.ccSteps = 0;
            set_tone_curve_params(p);
            // p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 15.0, 40.0, 20.0, -20.0 };
            set_dirpyr_denoise(p);
            const int iso = c.ii->getMetaData()->getISOSpeed();
            const double fnum = c.ii->getMetaData()->getFNumber();
            const double shutter_speed = c.ii->getMetaData()->getShutterSpeed();
            const Glib::ustring fname = c.ii->getMetaData()->getFileName();
            const int flashVal = read_flash_value(fname);
            // std::cout << "iso = " << iso << " fnum = " << fnum << " shutter_speed = " << shutter_speed << " flashVal = " << flashVal << std::endl;
            if ((approx(fnum, 4.0) && iso > 190 && flashVal == 0 && shutter_speed < 0.009 && iso != 1250) 
            || (approx(fnum, 4.0) && iso > 190 && flashVal == 0 && approx(shutter_speed, 0.0125))
            || (approx(fnum, 4.0) && iso == 250)
            || (approx(fnum, 4.0) && iso == 800)) {
                p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            }
        },
        84
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "D850");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            const auto fname = c.fname;
            // dump_exiv2_all_keys(fname, /*contains=*/nullptr, /*onlyCanon=*/false);
            // disable_lens_all(p);
            //  const auto fname = c.fname;

        // 1) 读取 Nikon CropArea
        CropBox cb = read_nikon_crop_from_exif(fname);
        if (cb.ok) {
            // 2) 取“传感器坐标”的整图尺寸（先 EXIF/Union，再必要时回退 LibRaw）
            int sensorW = 0, sensorH = 0;
            get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
            if (sensorW <= 0 || sensorH <= 0) {
                libraw_get_full_wh(fname, sensorW, sensorH);
            }

            if (sensorW > 0 && sensorH > 0) {
                // 3) 读取 EXIF 方向并把传感器坐标映射到显示坐标
                const int ori = read_exif_orientation(fname);
                int dx,dy,dw,dh, dispFullW,dispFullH;
                map_nikon_sensor_to_display_roi(ori, sensorW, sensorH,
                                          cb.x,cb.y,cb.w,cb.h,
                                          dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 显示坐标下裁剪框的边界钳制 + Bayer 偶数对齐
                // sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 用“真实显示画布”（LibRaw 有效区，按方向交换宽高）把 ROI 吸进去，避免后续被裁成方形
               int libW = 0, libH = 0;
               try {
                    std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                    if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                       const auto& s = raw_ptr->imgdata.sizes; // 未旋转有效区
                       if (ori == 6 || ori == 8 || ori == 5 || ori == 7) { libW = s.height; libH = s.width; }
                       else                                                { libW = s.width;  libH = s.height; }
                       raw_ptr->recycle();
                    }
               } catch (...) {}

               auto fit_inside = [](int& x,int& y,int& w,int& h,int W,int H){
                   // 保持中心点，尽量只缩 w/h
                    int cx = x + w/2;
                    int cy = y + h/2;

                    w = std::min(w, W);
                    h = std::min(h, H);

                    x = clampi(cx - w/2, 0, W - w);
                    y = clampi(cy - h/2, 0, H - h);
               };
               if (libW > 0 && libH > 0) fit_inside(dx,dy,dw,dh, libW, libH);
               else                      fit_inside(dx,dy,dw,dh, dispFullW, dispFullH);
               // 最后再做一次偶数对齐，避免 CFA 半像素
               sanitize_nikon_crop_even_align_neutral(dx,dy,dw,dh, (libW>0?libW:dispFullW), (libH>0?libH:dispFullH));
 

                // 5) 写入裁剪参数（注意关闭 resize 避免“再缩一次”）
                p.resize.enabled = false;
                p.crop.enabled   = true;
                p.crop.fixratio  = false;
                p.crop.x = dx - 4; p.crop.y = dy - 4; p.crop.w = dw; p.crop.h = dh;
        } 
        } 
            try_bind_dcp_exact(c, p);
            // std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());

            // p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::LENSFUNAUTOMATCH;
            // p.lensProf.useDist = true; 
            // p.lensProf.useVign = false; 
            // p.lensProf.useCA   = false;
            disable_lens_all(p);
            set_icm_params(p);

            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.183649, 0.5, 0.75, 18.0, 30.0, 17.0, -45.0 };
            // if (c.ii->getMetaData()->getExpComp() > 0.0) {
            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            // }
            set_dirpyr_denoise(p);
        },
        83
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
            return ieq(c.model, "ILCE-7RM5");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
                        if (is_sony_ycbcr(c.fname)) {
                const auto fname = c.fname;

                // CropBox cb = read_crop_from_exif(fname);
                CropBox cb = read_7m4_crop_from_exif(fname);
                if (!cb.ok) {
                    // std::fprintf(stderr,"[EXIF-Crop] none\n");
                } else {
                    int sensorW=0, sensorH=0;
                    infer_7m4_full_wh_from_exif_extents(fname, c.ii, sensorW, sensorH);
                    sanitize_7m4_crop_even_align(cb.x, cb.y, cb.w, cb.h, sensorW, sensorH);

                    // 3) 读 EXIF 方向
                    const int ori = read_exif_orientation(fname);

                    // 4) 拿“显示画布的真实全尺寸”（优先 LibRaw 的 sizes，再按 ori 交换）
                    int dispFullW = 0, dispFullH = 0;
                    try {
                        // LibRaw raw;
                        std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                        if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                            const auto& s = raw_ptr->imgdata.sizes; // 活动区尺寸（未旋转）
                            if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                                dispFullW = s.height;
                                dispFullH = s.width; 
                            } else {
                                dispFullW = s.width;
                                dispFullH = s.height;
                            }
                            raw_ptr->recycle();
                        }
                    } catch (...) {}
                    if (dispFullW <= 0 || dispFullH <= 0) {
                        // 回退用传感器整图尺寸推估（再按 ori 交换）
                        if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                            dispFullW = sensorH;
                            dispFullH = sensorW;
                        } else {
                            dispFullW = sensorW;
                            dispFullH = sensorH;
                        }
                    }

                    // 5) 把 sensor-space 的裁剪框映射到 display-space
                    int dx=0, dy=0, dw=0, dh=0, tmpW=0, tmpH=0;
                    map_sensor_to_display_roi(ori, sensorW, sensorH, cb.x, cb.y, cb.w, cb.h,
                                            dx,  dy,  dw,  dh,  tmpW,  tmpH);

                    // 6) 用“真实显示画布尺寸”做一次相交 + 偶数对齐，避免被后续流程再次裁掉
                    sanitize_crop_even_align(dx, dy, dw, dh, dispFullW, dispFullH);

                    // 7) 写入 p.crop（注意：这是显示坐标）
                    p.resize.enabled = false;     // 关键：避免额外缩放引发再次截断
                    p.crop.enabled   = true;
                    p.crop.fixratio  = false;
                    p.crop.x = dx; p.crop.y = dy; p.crop.w = dw; p.crop.h = dh;
                }

                disable_lens_all(p);
                p.raw.bayersensor.border = 0;
                use_fast_demosaic(p);
                p.rotate.degree = 0.0;
                p.perspective.render = false;
                p.distortion.amount = 0.0;

                try_bind_dcp_exact(c, p);
                // std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());
                p.icm.toneCurve = true;
                p.icm.applyHueSatMap = true;
                p.icm.applyLookTable = true;
                p.icm.applyBaselineExposureOffset = true;
                p.icm.workingProfile = "ProPhoto";
                p.icm.outputProfile  = "sRGB";

                p.toneCurve.histmatching     = false;
                p.toneCurve.fromHistMatching = false;
                p.toneCurve.curveMode  = ToneCurveMode::FILMLIKE;
                p.toneCurve.curveMode2  = ToneCurveMode::FILMLIKE;
                p.toneCurve.hrenabled  = true;
                p.toneCurve.method     = "ColorPropagation";
                p.toneCurve.curve = { 2.0, 0.238327, 0.535019, 0.824903, 0.0, 100.0, 50.0, -100.0 };
                p.toneCurve.curve2 = { 2.0, 0.25, 0.488327, 0.757782, 55.0, 16.0, 38.0, -20.0 };
                set_dirpyr_denoise(p);

            } else 
            {
                const auto fname = c.fname;

                // CropBox cb = read_crop_from_exif(fname);
                CropBox cb = read_7m4_crop_from_exif(fname);
                if (!cb.ok) {
                    // std::fprintf(stderr,"[EXIF-Crop] none\n");
                } else {

                    // 1) 取“传感器坐标”的整图尺寸（EXIF外接边界 -> LibRaw -> metadata 兜底）
                        int sensorW=0, sensorH=0;
                        get_7m4_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH); // 见前文提供的实现
                        if (sensorW <= 0 || sensorH <= 0) {
                            // std::fprintf(stderr,"[EXIF-Crop] full(sensor) unknown, skip\n");
                        }

                        // 2) 读取 Orientation（只读一次，保持一致）
                        const int ori = read_exif_orientation(fname);

                        // 3) 将“传感器坐标”裁剪框映射到“显示坐标”
                        int dx,dy,dw,dh, dispFullW, dispFullH;
                        map_sensor_to_display_roi(ori, sensorW, sensorH,
                                                cb.x,cb.y,cb.w,cb.h,
                                                dx,dy,dw,dh, dispFullW,dispFullH); // 见前文提供的实现

                        // 4) 只在“显示坐标”做边界钳制（不要再在传感器坐标里做偶数对齐了）
                        auto clip_display = [](int& x,int& y,int& w,int& h,int W,int H) {
                            if (x < 0) x = 0; 
                            if (y < 0) y = 0;
                            if (w < 1) w = 1; 
                            if (h < 1) h = 1;
                            if (x + w > W) w = W - x;
                            if (y + h > H) h = H - y;
                        };
                        clip_display(dx,dy,dw,dh, dispFullW,dispFullH);

                        int libW = 0, libH = 0;
                        try {
                            // LibRaw raw;
                            std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                            if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                                const auto& s = raw_ptr->imgdata.sizes;
                                // s.width/s.height 是“有效区”，未旋转
                                if (ori == 6 || ori == 8 || ori == 5 || ori == 7) {
                                    libW = s.height;
                                    libH = s.width;
                                } else {
                                    libW = s.width;
                                    libH = s.height;
                                }
                                raw_ptr->recycle();
                            }
                        } catch(...) {}

                        // B) 用“真实画布”吸收你的 ROI（先平移，后再缩；不要做偶数对齐）
                        auto fit_inside = [](int& x,int& y,int& w,int& h,int W,int H){
                            // 右边越界 -> 先向左平移，不够再减宽
                            int overR = (x + w) - W;
                            if (overR > 0) {
                                int shift = std::min(x, overR);
                                x -= shift;
                                overR -= shift;
                                if (overR > 0) w -= overR;
                            }
                            // 下边越界 -> 先向上平移，不够再减高
                            int overB = (y + h) - H;
                            if (overB > 0) {
                                int shift = std::min(y, overB);
                                y -= shift;
                                overB -= shift;
                                if (overB > 0) h -= overB;
                            }
                            // 左/上越界的兜底（极少见）
                            if (x < 0) { w += x; x = 0; }
                            if (y < 0) { h += y; y = 0; }
                            if (x + w > W) w = W - x;
                            if (y + h > H) h = H - y;
                            if (w < 1) w = 1;
                            if (h < 1) h = 1;
                        };

                        if (libW > 0 && libH > 0) {
                            fit_inside(dx,dy,dw,dh, libW,libH);
                        } else {
                            // 拿不到 LibRaw，就退回你已有的 dispFullW/dispFullH
                            fit_inside(dx,dy,dw,dh, dispFullW,dispFullH);
                        }

                        // 然后再写入 p.crop（保持你原来的写法）
                        p.resize.enabled = false;
                        p.crop.enabled   = true;
                        p.crop.fixratio  = false;
                        // 根据方向判断是否是竖图，并在竖图上加偏移
                        // if (ori == 6 || ori == 8) { // 竖图
                        //     p.crop.y = dy;  // 竖图加上偏移
                        // } else { // 横图或其他方向
                        //     p.crop.y = dy;  // 无偏移
                        // }
                        p.crop.x = dx;
                        p.crop.y = dy;

                        if (ori == 8)
                        {
                             p.crop.y = dy + 30;
                        } else if (ori == 6) {
                             p.crop.x = dx + 20;
                        }

                        p.crop.w = dw; 
                        p.crop.h = dh;
                    }
                disable_lens_all(p);
                p.raw.bayersensor.border = 0;
                use_fast_demosaic(p);
                p.rotate.degree = 0.0;
                p.perspective.render = false;
                p.distortion.amount = 0.0;

                try_bind_dcp_exact(c, p);
                // std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());

                p.icm.toneCurve = true;
                p.icm.applyHueSatMap = true;
                p.icm.applyLookTable = true;
                p.icm.applyBaselineExposureOffset = true;
                p.icm.workingProfile = "ProPhoto";
                p.icm.outputProfile  = "sRGB";

                p.toneCurve.histmatching     = false;
                p.toneCurve.fromHistMatching = false;
                p.toneCurve.curveMode  = ToneCurveMode::FILMLIKE;
                p.toneCurve.hrenabled  = true;
                p.toneCurve.method     = "ColorPropagation";
                p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 50.0, 20.0, 20.0, -35.0 };

                set_dirpyr_denoise(p);
            }
        },
        82
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "Z 6");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            const auto fname = c.fname;
            // dump_exiv2_all_keys(fname, /*contains=*/nullptr, /*onlyCanon=*/false);
            // disable_lens_all(p);
            //  const auto fname = c.fname;

        // 1) 读取 Nikon CropArea
        CropBox cb = read_nikon_crop_from_exif(fname);
        if (cb.ok) {
            // 2) 取“传感器坐标”的整图尺寸（先 EXIF/Union，再必要时回退 LibRaw）
            int sensorW = 0, sensorH = 0;
            get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
            if (sensorW <= 0 || sensorH <= 0) {
                libraw_get_full_wh(fname, sensorW, sensorH);
            }

            if (sensorW > 0 && sensorH > 0) {
                // 3) 读取 EXIF 方向并把传感器坐标映射到显示坐标
                const int ori = read_exif_orientation(fname);
                int dx,dy,dw,dh, dispFullW,dispFullH;
                map_nikon_sensor_to_display_roi(ori, sensorW, sensorH,
                                          cb.x,cb.y,cb.w,cb.h,
                                          dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 显示坐标下裁剪框的边界钳制 + Bayer 偶数对齐
                // sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 用“真实显示画布”（LibRaw 有效区，按方向交换宽高）把 ROI 吸进去，避免后续被裁成方形
               int libW = 0, libH = 0;
               try {
                //    LibRaw raw;
                    std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                   if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                       const auto& s = raw_ptr->imgdata.sizes; // 未旋转有效区
                       if (ori == 6 || ori == 8 || ori == 5 || ori == 7) { libW = s.height; libH = s.width; }
                       else                                                { libW = s.width;  libH = s.height; }
                       raw_ptr->recycle();
                   }
               } catch (...) {}

               auto fit_inside = [](int& x,int& y,int& w,int& h,int W,int H){
                   // 保持中心点，尽量只缩 w/h
                    int cx = x + w/2;
                    int cy = y + h/2;

                    w = std::min(w, W);
                    h = std::min(h, H);

                    x = clampi(cx - w/2, 0, W - w);
                    y = clampi(cy - h/2, 0, H - h);
               };
               if (libW > 0 && libH > 0) fit_inside(dx,dy,dw,dh, libW, libH);
               else                      fit_inside(dx,dy,dw,dh, dispFullW, dispFullH);
               // 最后再做一次偶数对齐，避免 CFA 半像素
               sanitize_nikon_crop_even_align_neutral(dx,dy,dw,dh, (libW>0?libW:dispFullW), (libH>0?libH:dispFullH));
 

                // 5) 写入裁剪参数（注意关闭 resize 避免“再缩一次”）
                p.resize.enabled = false;
                p.crop.enabled   = true;
                p.crop.fixratio  = false;
                p.crop.x = dx - 4; p.crop.y = dy - 4; p.crop.w = dw; p.crop.h = dh;
            }
        } 
            try_bind_dcp_exact(c, p);
            std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());

            p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::LENSFUNAUTOMATCH;
            p.lensProf.useDist = true; 
            p.lensProf.useVign = true; 
            p.lensProf.useCA   = true;
            p.lensProf.distortionAmount = 1.0;
            p.lensProf.vignetteAmount = 1.0;
            // disable_lens_all(p);
            set_icm_params(p);
            use_fast_demosaic(p);
            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 15.0, 30.0, 15.0, -30.0 };
            // if (c.ii->getMetaData()->getExpComp() > 0.0) {
            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            // }
            set_dirpyr_denoise(p);
        },
        81
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "Z 7");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            const auto fname = c.fname;
            // dump_exiv2_all_keys(fname, /*contains=*/nullptr, /*onlyCanon=*/false);
            // disable_lens_all(p);
            //  const auto fname = c.fname;

        // 1) 读取 Nikon CropArea
        CropBox cb = read_nikon_crop_from_exif(fname);
        if (cb.ok) {
            // 2) 取“传感器坐标”的整图尺寸（先 EXIF/Union，再必要时回退 LibRaw）
            int sensorW = 0, sensorH = 0;
            get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
            if (sensorW <= 0 || sensorH <= 0) {
                libraw_get_full_wh(fname, sensorW, sensorH);
            }

            if (sensorW > 0 && sensorH > 0) {
                // 3) 读取 EXIF 方向并把传感器坐标映射到显示坐标
                const int ori = read_exif_orientation(fname);
                int dx,dy,dw,dh, dispFullW,dispFullH;
                map_nikon_sensor_to_display_roi(ori, sensorW, sensorH,
                                          cb.x,cb.y,cb.w,cb.h,
                                          dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 显示坐标下裁剪框的边界钳制 + Bayer 偶数对齐
                // sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 用“真实显示画布”（LibRaw 有效区，按方向交换宽高）把 ROI 吸进去，避免后续被裁成方形
               int libW = 0, libH = 0;
               try {
                //    LibRaw raw;
                    std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                   if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                       const auto& s = raw_ptr->imgdata.sizes; // 未旋转有效区
                       if (ori == 6 || ori == 8 || ori == 5 || ori == 7) { libW = s.height; libH = s.width; }
                       else                                                { libW = s.width;  libH = s.height; }
                       raw_ptr->recycle();
                   }
               } catch (...) {}

               auto fit_inside = [](int& x,int& y,int& w,int& h,int W,int H){
                   // 保持中心点，尽量只缩 w/h
                    int cx = x + w/2;
                    int cy = y + h/2;

                    w = std::min(w, W);
                    h = std::min(h, H);

                    x = clampi(cx - w/2, 0, W - w);
                    y = clampi(cy - h/2, 0, H - h);
               };
               if (libW > 0 && libH > 0) fit_inside(dx,dy,dw,dh, libW, libH);
               else                      fit_inside(dx,dy,dw,dh, dispFullW, dispFullH);
               // 最后再做一次偶数对齐，避免 CFA 半像素
               sanitize_nikon_crop_even_align_neutral(dx,dy,dw,dh, (libW>0?libW:dispFullW), (libH>0?libH:dispFullH));
 

                // 5) 写入裁剪参数（注意关闭 resize 避免“再缩一次”）
                p.resize.enabled = false;
                p.crop.enabled   = true;
                p.crop.fixratio  = false;
                p.crop.x = dx - 4; p.crop.y = dy - 4; p.crop.w = dw; p.crop.h = dh;
            }
        } 
            try_bind_dcp_exact(c, p);
            std::printf("inputProfile = %s\n", p.icm.inputProfile.c_str());

            p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::LENSFUNAUTOMATCH;
            p.lensProf.useDist = true; 
            p.lensProf.useVign = false; 
            p.lensProf.useCA   = false;
            p.lensProf.distortionAmount = 1.0;
            p.lensProf.vignetteAmount = 1.0;
            // disable_lens_all(p);
            set_icm_params(p);
            use_fast_demosaic(p);
            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 25.0, 25.0, 10.0, -25.0 };
            // if (c.ii->getMetaData()->getExpComp() > 0.0) {
            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            // }
            set_dirpyr_denoise(p);
        },
        80
    );

    _model_rules.emplace_back(
        [](const DecodeCtx& c){
             return ieq(c.model, "Z 7 2");
        },
        [](const DecodeCtx& c, rtengine::procparams::ProcParams& p){
            const auto fname = c.fname;
            // dump_exiv2_all_keys(fname, /*contains=*/nullptr, /*onlyCanon=*/false);
            // disable_lens_all(p);
            //  const auto fname = c.fname;

        // Temporarily keep RawTherapee's native RAW geometry for Nikon Z 7 II.
        // The previous custom CropArea/display-coordinate mapping produced
        // valid-looking ProcParams but processImage() returned 4716x3.
#if 0
        // 1) 读取 Nikon CropArea
        CropBox cb = read_nikon_crop_from_exif(fname);
        if (cb.ok) {
            // 2) 取“传感器坐标”的整图尺寸（先 EXIF/Union，再必要时回退 LibRaw）
            int sensorW = 0, sensorH = 0;
            get_sensor_full_wh_robust(fname, c.ii, sensorW, sensorH);
            if (sensorW <= 0 || sensorH <= 0) {
                libraw_get_full_wh(fname, sensorW, sensorH);
            }

            if (sensorW > 0 && sensorH > 0) {
                // 3) 读取 EXIF 方向并把传感器坐标映射到显示坐标
                const int ori = read_exif_orientation(fname);
                int dx,dy,dw,dh, dispFullW,dispFullH;
                map_nikon_sensor_to_display_roi(ori, sensorW, sensorH,
                                          cb.x,cb.y,cb.w,cb.h,
                                          dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 显示坐标下裁剪框的边界钳制 + Bayer 偶数对齐
                // sanitize_crop_even_align(dx,dy,dw,dh, dispFullW,dispFullH);

                // 4) 用“真实显示画布”（LibRaw 有效区，按方向交换宽高）把 ROI 吸进去，避免后续被裁成方形
               int libW = 0, libH = 0;
               try {
                //    LibRaw raw;
                    std::shared_ptr<LibRaw> raw_ptr = std::make_shared<LibRaw>();
                   if (check_libraw_open(raw_ptr, fname) == LIBRAW_SUCCESS) {
                       const auto& s = raw_ptr->imgdata.sizes; // 未旋转有效区
                       if (ori == 6 || ori == 8 || ori == 5 || ori == 7) { libW = s.height; libH = s.width; }
                       else                                                { libW = s.width;  libH = s.height; }
                       raw_ptr->recycle();
                   }
               } catch (...) {}

               auto fit_inside = [](int& x,int& y,int& w,int& h,int W,int H){
                   // 保持中心点，尽量只缩 w/h
                    int cx = x + w/2;
                    int cy = y + h/2;

                    w = std::min(w, W);
                    h = std::min(h, H);

                    x = clampi(cx - w/2, 0, W - w);
                    y = clampi(cy - h/2, 0, H - h);
               };
               if (libW > 0 && libH > 0) fit_inside(dx,dy,dw,dh, libW, libH);
               else                      fit_inside(dx,dy,dw,dh, dispFullW, dispFullH);
               // 最后再做一次偶数对齐，避免 CFA 半像素
               sanitize_nikon_crop_even_align_neutral(dx,dy,dw,dh, (libW>0?libW:dispFullW), (libH>0?libH:dispFullH));
 

                // 5) 写入裁剪参数（注意关闭 resize 避免“再缩一次”）
                p.resize.enabled = false;
                p.crop.enabled   = true;
                p.crop.fixratio  = false;
                p.crop.x = dx - 4; p.crop.y = dy - 4; p.crop.w = dw; p.crop.h = dh;
            }
        }
#endif
            try_bind_dcp_exact(c, p);

            p.lensProf.lcMode  = rtengine::procparams::LensProfParams::LcMode::LENSFUNAUTOMATCH;
            p.lensProf.useDist = true; 
            p.lensProf.useVign = true; 
            p.lensProf.useCA   = true;
            p.lensProf.distortionAmount = 1.0;
            p.lensProf.vignetteAmount = 1.0;
            // disable_lens_all(p);
            set_icm_params(p);
            use_fast_demosaic(p);
            set_tone_curve_params(p);
            p.toneCurve.curve = { 2.0, 0.25, 0.5, 0.75, 0.0, 90.0, 70.0, -70.0 };
            // if (c.ii->getMetaData()->getExpComp() > 0.0) {
            //     p.toneCurve.expcomp = c.ii->getMetaData()->getExpComp() + 1.0;
            // }
            set_dirpyr_denoise(p);
        },
        79
    );

}

void apply_default_rule(const DecodeCtx& ctx,
                               rtengine::procparams::ProcParams& p)
{
    // DSC02364.arw decode 无法自动白平衡导致偏暗问题
    // 比如：p.exposure = 默认值；p.whiteBalance = 默认值；之类
    disable_lens_all(p);
    p.icm.inputProfile = "";
    p.icm.toneCurve = false;
    p.icm.applyHueSatMap = false;
    p.icm.applyLookTable = false;
    p.icm.applyBaselineExposureOffset = false;
    p.icm.workingProfile = "ProPhoto";
    p.icm.outputProfile  = "sRGB";
    p.raw.bayersensor.method = RAWParams::BayerSensor::getMethodString(
                RAWParams::BayerSensor::Method::AMAZE);
    p.raw.bayersensor.ccSteps = 0;
    p.toneCurve.histmatching = true;
    // 诊断开关：RAWENGINE_NO_HISTMATCH=1 时关闭直方图匹配（该步骤需解码内嵌缩略图，
    // 是 stage_init 里的主要耗时项），用于对比验证 LibRAWEngine 与 RT 的解码差距来源
    if (const char* e = std::getenv("RAWENGINE_NO_HISTMATCH"); e && e[0] != '\0' && e[0] != '0') {
        p.toneCurve.histmatching = false;
    }
    p.toneCurve.fromHistMatching = false;

    p.toneCurve.clampOOG = true;
    p.toneCurve.curveMode = ToneCurveMode::FILMLIKE;
    set_dirpyr_denoise(p);

}

bool apply_rules(const DecodeCtx& ctx, rtengine::procparams::ProcParams& p,
                 bool metadataOnly = false) {
    // std::vector<const ModelRule*> ordered;
    // ordered.reserve(rules.size());
    // for (auto& r : rules) ordered.push_back(&r);
    // std::sort(rules.begin(), rules.end(),
    //           [](const ModelRule& a, const ModelRule& b){ return a.priority < b.priority; });
    bool matched = false;
    for (const auto &r : _model_rules) {
        if (r.match(ctx)) {
            // Never silently apply the default rule when a matching rule cannot
            // run without InitialImage: it may select a different border/coarse.
            if (metadataOnly && !r.metadataSafe) return false;
            r.apply(ctx, p);
            matched = true;
            break;
        }
    }

    // 没有任何规则命中，走兜底
    if (!matched) {
        apply_default_rule(ctx, p);
    }
    return true;
}

// ======================= 初始化/解码/释放 =======================

static int rawengine_init_impl(const char* explicit_resource_path) {
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");

    Gio::init();

#if defined(_OPENMP) && ((defined(TARGET_OS_IOS) && TARGET_OS_IOS) || defined(__ANDROID__))
    // 移动端(iOS/Android)放开 OpenMP 但限 4 线程。实测把线程提到 6/8 并不加快解码
    // （load 是 libraw 单线程解包、process 内存带宽受限），反而多占核加剧首屏期间对 GUI/内嵌
    // 快图线程的争用。限 4：拿到一定多核加速，又给 UI/内嵌预览留核。桌面(非移动端)不受影响。
    omp_set_num_threads(4);
#endif

    // In RawTherapee, options and paths are managed by the App singleton.
    // We set the lensfun paths and then call Options::load() which uses App::get().
    Options& options = App::get().mut_options();

#ifdef BUILD_BUNDLE
    char exname[512] = {0};
    Glib::ustring exePath;
#ifdef _WIN32
    WCHAR exnameU[512] = {0};
    GetModuleFileNameW(NULL, exnameU, 511);
    WideCharToMultiByte(CP_UTF8, 0, exnameU, -1, exname, 511, 0, 0);
    exePath = Glib::path_get_dirname(exname);

#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
        
    std::vector<char> buffer_path(size);
    if (_NSGetExecutablePath(buffer_path.data(), &size) == 0) {
        std::string path = std::string(buffer_path.data());
#if defined(OSX_DEV_BUILD)
        size_t buildPos = path.find_last_of('/');
        if (buildPos != std::string::npos) {
            exePath = path.substr(0, buildPos + 1);
        }
#else
        std::size_t pos = path.find("/Contents/");
        if (pos != std::string::npos) {
            exePath = path.substr(0, pos + 9);
        }
#endif
    }
#else
    if (readlink("/proc/self/exe", exname, 511) < 0) {
        strncpy(exname, argv0.c_str(), 511);
    }
#endif

    // 显式资源路径优先；未提供时按可执行文件目录推断。
    // 注意不能先赋值再走下面的 exe 相对路径分支——DATA_SEARCH_PATH 是相对路径（"."），
    // 会把显式路径无条件覆盖掉（旧 init_with_resource_path 在 Windows 上因此从未生效）。
    const bool has_explicit_path = explicit_resource_path && explicit_resource_path[0] != '\0';
    if (has_explicit_path) {
        argv0 = explicit_resource_path;
        externalPath = explicit_resource_path;
    }

#if defined(__APPLE__) && TARGET_OS_IPHONE
    // iOS resources are copied into the application bundle root by the
    // PhotoEditor target.  ../Resources points outside the signed bundle and
    // is therefore not available on a device.
    if (!has_explicit_path)
        argv0 = exePath;
#else
    if (!has_explicit_path) {
        if (Glib::path_is_absolute(DATA_SEARCH_PATH)) {
            argv0 = DATA_SEARCH_PATH;
        } else {
            argv0 = Glib::build_filename(exePath, DATA_SEARCH_PATH);
            // 嵌入式应用可能把资源根直接部署在可执行文件同目录（PhotoEditor
            // Windows 即如此），而 DATA_SEARCH_PATH 仍沿用 bundle 的 ../Resources。
            // 配置路径没有资源根时回退到可执行文件目录，避免 DCP/ICC/lensfun 全找不到。
            const auto hasResourceRoot = [](const Glib::ustring& path) {
                return Glib::file_test(Glib::build_filename(path, "profiles"), Glib::FILE_TEST_IS_DIR)
                    || Glib::file_test(Glib::build_filename(path, "iccprofiles"), Glib::FILE_TEST_IS_DIR)
                    || Glib::file_test(Glib::build_filename(path, "dcpprofiles"), Glib::FILE_TEST_IS_DIR);
            };
            if (!hasResourceRoot(argv0) && hasResourceRoot(exePath)) {
                argv0 = exePath;
            }
        }
    }
#endif


    if (Glib::path_is_absolute(CREDITS_SEARCH_PATH)) creditsPath = CREDITS_SEARCH_PATH;
    else creditsPath = Glib::build_filename(exePath, CREDITS_SEARCH_PATH);

#if defined(__APPLE__) && TARGET_OS_IPHONE
    if (!has_explicit_path)
        externalPath = exePath;
#else
    if (!has_explicit_path) {
        if (Glib::path_is_absolute(EXTERNAL_PATH)) externalPath = EXTERNAL_PATH;
        else externalPath = Glib::build_filename(exePath, EXTERNAL_PATH);
    }
#endif


    if (Glib::path_is_absolute(LICENCE_SEARCH_PATH)) licensePath = LICENCE_SEARCH_PATH;
    else licensePath = Glib::build_filename(exePath, LICENCE_SEARCH_PATH);

    // lensfun 数据库路径：优先用编译期配置（macOS bundle 等场景）；
    // 编译期未配置（当前 Windows 构建为空串）时指向资源根目录下的 lensfun/ 子目录（绝对路径）。
    // 不能依赖 lensfunDbBundleDirectory 回退分支——LFDatabase::init("") 在 Windows 下加载
    // 默认目录会"成功"返回空库，ok=true 导致 bundle 路径永远不被尝试。
    // 部署形态：<资源根>/lensfun/version_1/*.xml
    if (LENSFUN_DB_PATH[0] != '\0') {
        options.rtSettings.lensfunDbDirectory = LENSFUN_DB_PATH;
        options.rtSettings.lensfunDbBundleDirectory = LENSFUN_DB_PATH;
    } else {
        options.rtSettings.lensfunDbDirectory = Glib::build_filename(argv0, "lensfun");
        options.rtSettings.lensfunDbBundleDirectory = "";
    }

    // Sync paths into App
    App::get().setArgv0(argv0);
    App::get().setCreditsPath(creditsPath);
    App::get().setLicensePath(licensePath);

#else
    argv0 = DATA_SEARCH_PATH;
    creditsPath = CREDITS_SEARCH_PATH;
    licensePath = LICENCE_SEARCH_PATH;
    if (LENSFUN_DB_PATH[0] != '\0') {
        options.rtSettings.lensfunDbDirectory = LENSFUN_DB_PATH;
        options.rtSettings.lensfunDbBundleDirectory = LENSFUN_DB_PATH;
    } else {
        options.rtSettings.lensfunDbDirectory = Glib::build_filename(argv0, "lensfun");
        options.rtSettings.lensfunDbBundleDirectory = "";
    }
    App::get().setArgv0(argv0);


    App::get().setCreditsPath(creditsPath);
    App::get().setLicensePath(licensePath);
#endif

    try {
        Options::load(false);
    } catch (Options::Error& e) {
        std::cerr << "\nFATAL ERROR:\n" << e.get_msg() << std::endl;
        return -2;
    }

    // Options::load 会把 rtSettings.lensfunDbDirectory 重置为空（options.cc 默认值），
    // 其内部的 rtengine::init 因此加载了空 lensfun 库。编译期未配置 LENSFUN_DB_PATH 时，
    // 这里用资源根下的 lensfun/ 显式重载，保证 rte_camera_list / rte_lens_list /
    // rte_detect_lens 可用。
    if (LENSFUN_DB_PATH[0] == '\0') {
        rtengine::LFDatabase::init(Glib::build_filename(argv0, "lensfun"));
    }


    if (options.is_defProfRawMissing()) {
        options.defProfRaw = DEFPROFILE_RAW;
        std::cerr << "\nThe default profile for raw photos could not be found or is not set.\n"
                     "Please check your profiles' directory, it may be missing or damaged.\n"
                     "\"" << DEFPROFILE_RAW << "\" will be used instead.\n\n";
    }
    if (options.is_bundledDefProfRawMissing()) {
        std::cerr << "\nThe bundled profile \"" << options.defProfRaw << "\" could not be found!\n"
                     "Your installation could be damaged.\n"
                     "Default internal values will be used instead.\n\n";
        options.defProfRaw = DEFPROFILE_INTERNAL;
    }

    if (options.is_defProfImgMissing()) {
        options.defProfImg = DEFPROFILE_IMG;
        std::cerr << "\nThe default profile for non-raw photos could not be found or is not set.\n"
                     "Please check your profiles' directory, it may be missing or damaged.\n"
                     "\"" << DEFPROFILE_IMG << "\" will be used instead.\n\n";
    }
    if (options.is_bundledDefProfImgMissing()) {
        std::cerr << "\nThe bundled profile " << options.defProfImg << " could not be found!\n"
                     "Your installation could be damaged.\n"
                     "Default internal values will be used instead.\n\n";
        options.defProfImg = DEFPROFILE_INTERNAL;
    }

    TIFFSetWarningHandler(nullptr);

    // 资源包的 external/ 优先。保留旧部署路径，但不能因其中已有一份 DCP
    // 就跳过整个 external/；对每个文件名合并，资源包同名项优先。
    const Glib::ustring externalSubdir = Glib::build_filename(argv0, "external");
    auto& externalDcps = external_dcp_map();
    externalDcps.clear();
    if (Glib::file_test(externalSubdir, Glib::FILE_TEST_IS_DIR)) {
        externalDcps = find_dcp_files(externalSubdir.raw());
    }
    if (externalPath != externalSubdir && Glib::file_test(externalPath, Glib::FILE_TEST_IS_DIR)) {
        auto legacyDcps = find_dcp_files(externalPath.raw());
        externalDcps.merge(legacyDcps);
    }

#ifndef _WIN32
    if (Glib::file_test(Glib::build_filename(options.rtdir, "cache"), Glib::FILE_TEST_IS_DIR) &&
        !Glib::file_test(options.cacheBaseDir, Glib::FILE_TEST_IS_DIR))
    {
        if (g_rename(Glib::build_filename(options.rtdir, "cache").c_str(), options.cacheBaseDir.c_str()) == -1) {
            std::cout << "g_rename " << Glib::build_filename(options.rtdir, "cache").c_str()
                      << " => " << options.cacheBaseDir.c_str() << " failed.\n";
        }
    }
#endif

    // RAWENGINE_ONLY 构建里 Options::load 不保证调用 rtengine::init，全局 rtengine::settings
    // 可能为 null，首次全量 RAW 解码在 RawImage::loadRaw 读 settings->verbose 时会空指针崩溃。
    // 这里显式初始化引擎：装上 settings 并建好 ICC/DCP/相机常数/Profile/LensFun 等 store。
    // 幂等：已初始化则跳过。
    if (!rtengine::settings) {
        // Options::load 会把 lensfun 目录重置为空（options.cc 默认值），这里按资源根恢复，
        // 保证 init 内部的 LFDatabase::init 加载到正确的 lensfun 库。
        if (LENSFUN_DB_PATH[0] != '\0') {
            options.rtSettings.lensfunDbDirectory = LENSFUN_DB_PATH;
            options.rtSettings.lensfunDbBundleDirectory = LENSFUN_DB_PATH;
        } else {
            options.rtSettings.lensfunDbDirectory = Glib::build_filename(argv0, "lensfun");
            options.rtSettings.lensfunDbBundleDirectory = "";
        }
        rtengine::init(&options.rtSettings, argv0, argv0, true);
    }

    build_rules();
    return 0;
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_api_version(void)
{
    return RTE_API_VERSION;
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_raw_session_api_version(void)
{
    return RTE_RAW_SESSION_API_VERSION;
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_engine_init(const rte_engine_options* options)
{
    try {
    std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
    // Reinitializing stores under a retained processor would invalidate its state.
    if (!rawengine_sessions().empty()) return -2;
    if (options) {
        for (int value : options->reserved) {
            if (value) return -1;
        }
    }
    const char* resource_path = (options && options->resource_path && options->resource_path[0] != '\0')
        ? options->resource_path
        : nullptr;
    return rawengine_init_impl(resource_path);
    } catch (...) { return -2; }
}


// 按解码选项 rte_decode_options.demosaic 覆盖 Bayer 去马赛克算法（预览可选快速算法）。
// DEFAULT 或未知值时保持规则系统的原有选择（通常 AMaZE）。无论是否覆盖，都会把最终生效的算法打进
// perf 日志，便于事后确认本次用的是哪个算法。仅作用于 Bayer；X-Trans(富士)维持默认。
static void apply_demosaic_override(rtengine::procparams::ProcParams& p, int demosaic,
                                    const std::string& perf_file)
{
    using BayerSensor = rtengine::procparams::RAWParams::BayerSensor;

    static const std::map<int, BayerSensor::Method> quality_map = {
        {RTE_DEMOSAIC_FAST,          BayerSensor::Method::FAST},
        {RTE_DEMOSAIC_VNG4,          BayerSensor::Method::VNG4},
        {RTE_DEMOSAIC_RCD,           BayerSensor::Method::RCD},
        {RTE_DEMOSAIC_DCB,           BayerSensor::Method::DCB},
        {RTE_DEMOSAIC_LMMSE,         BayerSensor::Method::LMMSE},
        {RTE_DEMOSAIC_IGV,           BayerSensor::Method::IGV},
        {RTE_DEMOSAIC_AHD,           BayerSensor::Method::AHD},
        {RTE_DEMOSAIC_EAHD,          BayerSensor::Method::EAHD},
        {RTE_DEMOSAIC_HPHD,          BayerSensor::Method::HPHD},
        {RTE_DEMOSAIC_AMAZE,         BayerSensor::Method::AMAZE},
        {RTE_DEMOSAIC_AMAZEVNG4,     BayerSensor::Method::AMAZEVNG4},
        {RTE_DEMOSAIC_RCDVNG4,       BayerSensor::Method::RCDVNG4},
        {RTE_DEMOSAIC_DCBVNG4,       BayerSensor::Method::DCBVNG4},
        {RTE_DEMOSAIC_AMAZEBILINEAR, BayerSensor::Method::AMAZEBILINEAR},
        {RTE_DEMOSAIC_RCDBILINEAR,   BayerSensor::Method::RCDBILINEAR},
        {RTE_DEMOSAIC_DCBBILINEAR,   BayerSensor::Method::DCBBILINEAR},
        {RTE_DEMOSAIC_MONO,          BayerSensor::Method::MONO},
        {RTE_DEMOSAIC_NONE,          BayerSensor::Method::NONE},
    };

    if (demosaic != RTE_DEMOSAIC_DEFAULT) {
        const auto it = quality_map.find(demosaic);
        if (it != quality_map.end()) {
            p.raw.bayersensor.method = BayerSensor::getMethodString(it->second);
        } else {
            std::cerr << "rte demosaic: unknown quality " << demosaic << ", keep default\n";
        }
    }

    rawperf::log_info(perf_file, "demosaic_method",
                      "bayer=" + rawperf::sanitize(p.raw.bayersensor.method.raw())
                      + " xtrans=" + rawperf::sanitize(p.raw.xtranssensor.method.raw()));

}

static int rawengine_to_rgba(rtengine::IImagefloat* image, void** buffer,
                             int* length, int* width, int* height)
{
    auto* img = dynamic_cast<rtengine::Imagefloat*>(image);
    if (!img) return -2;
    const int w = img->getWidth(), h = img->getHeight();
    // Public rte_image_buffer.size is int. Check BEFORE any multiplication.
    if (w <= 0 || h <= 0 || w > std::numeric_limits<int>::max() / 4 / h) return -2;
    const size_t bytes = size_t(w) * size_t(h) * 4;
    std::vector<unsigned char> row(size_t(w) * 3);
    std::unique_ptr<void, decltype(&std::free)> rgba(std::malloc(bytes), &std::free);
    if (!rgba) return -2;
    auto* dst = static_cast<unsigned char*>(rgba.get());
    for (int y = 0; y < h; ++y) {
        img->getScanline(y, row.data(), 8);
        for (size_t x = 0; x < size_t(w); ++x) {
            *dst++ = row[x * 3];
            *dst++ = row[x * 3 + 1];
            *dst++ = row[x * 3 + 2];
            *dst++ = 255;
        }
    }
    *buffer = rgba.release();
    *length = static_cast<int>(bytes);
    *width = w;
    *height = h;
    return 0;
}

static bool rawengine_fallback_crop(rtengine::InitialImage* ii, bool crop_enabled,
                                    void** buffer, int* length, int* width, int* height,
                                    int* crop_x = nullptr, int* crop_y = nullptr)
{
    if (crop_x) *crop_x = 0;
    if (crop_y) *crop_y = 0;
    if (crop_enabled) return false;
    const auto fname = ii->getMetaData()->getFileName();
    rawperf::Timer t(fname.raw(), "fallback_crop");
    CropBox cb = read_crop_from_exif(fname);
    if (cb.ok) {
        int fullW = 0, fullH = 0;
        get_sensor_full_wh_robust(fname, ii, fullW, fullH);
        return final_fallback_fractional_crop(*width, *height, fullW, fullH,
                                             cb.x, cb.y, cb.w, cb.h, read_exif_orientation(fname),
                                             buffer, length, width, height, 96, crop_x, crop_y);
    }
    return false;
}

// 场景线性 DNG source 平面：只保留与色彩无关的规则结果（裁切/边框/去马赛克/镜头/预处理），
// 撤销所有影调与外观相关项——机型 tone 曲线/expcomp/直方图匹配、DCP HueSatMap/LookTable/
// tone/BaselineExposureOffset——并统一用相机 as-shot 白平衡与 Standard DCP。
// 这些都由调用方在场景线性域按 DCP/元数据施加，保证所有机型同一套通用流程。
static bool bind_scene_linear_dcp(const DecodeCtx& c, rtengine::RawImageSource& src,
                                  rtengine::procparams::ColorManagementParams& icm)
{
    src.setSceneLinearMode(true);
    if (c.externalDcp) {
        const auto tryStandard = [&](const std::string& camera) {
            const std::string base = to_lowercase(camera + " Standard");
            for (int v = 9; v >= 1; --v) {
                const std::string name = v == 1 ? base + ".dcp" : base + " v" + std::to_string(v) + ".dcp";
                auto it = c.externalDcp->find(name);
                if (it != c.externalDcp->end()) {
                    icm.inputProfile = it->second;
                    if (src.sceneLinearDcpUsable(icm)) {
                        return true;
                    }
                }
            }
            return false;
        };
        const auto* levels = src.sceneLinearLevels();
        const std::string exifCamera = c.make + " " + c.model;
        if (levels && !levels->canonicalCamera.empty() && tryStandard(levels->canonicalCamera)) {
            return true;
        }
        if ((!levels || to_lowercase(levels->canonicalCamera) != to_lowercase(exifCamera))
            && tryStandard(exifCamera)) {
            return true;
        }
    }
    // 使用 RT 的机型短名和别名，由 DCPStore 查 dcpprofiles；不能回退到 ICC/相机矩阵。
    icm.inputProfile = "(cameraICC)";
    return src.sceneLinearDcpUsable(icm);
}

static bool apply_scene_linear_params(const DecodeCtx& c, rtengine::procparams::ProcParams& p)
{
    p.raw.sceneLinearDng = true;
    p.icm.workingProfile = "ProPhoto";
    p.icm.toneCurve = false;
    p.icm.applyHueSatMap = false;
    p.icm.applyLookTable = false;
    p.icm.applyBaselineExposureOffset = false;
    p.wb.enabled = true;
    p.wb.method = "Camera";
    const rtengine::procparams::ToneCurveParams defaults;
    p.toneCurve = defaults;
    p.toneCurve.histmatching = false;
    p.toneCurve.fromHistMatching = false;
    p.toneCurve.autoexp = false;
    p.toneCurve.expcomp = 0.0;
    auto* src = c.ii ? dynamic_cast<rtengine::RawImageSource*>(c.ii->getImageSource()) : nullptr;
    return src && bind_scene_linear_dcp(c, *src, p.icm);
}

// 解码实现：decode/session 共用加载、规则、镜头、去马赛克和 job 装配。
#ifdef _WIN32
extern "C" void rte_set_omp_log_callback(rawomp::Sink callback)
{
    rawomp::sink().store(callback);
}
#endif

static int rawengine_decode_impl(const char* filename, rte_scale_mode scale,
                                 const rte_lens_options* lens_params, int demosaic, int force_raw,
                                 void** buffer, int* length, int* width, int* height,
                                 int* native_width = nullptr, int* native_height = nullptr,
                                 int* crop_applied = nullptr, int* crop_x = nullptr, int* crop_y = nullptr,
                                 int* fallback_crop_applied = nullptr,
                                 int* original_width = nullptr, int* original_height = nullptr,
                                 rte_raw_session* session = nullptr)
{

    unsigned errors = 0;
    fast_export = true;
    App::get().mut_options().saveUsePathTemplate = false;


    Glib::ustring inputFile(fname_to_utf8(filename));

    const std::string perf_file = inputFile.raw();
    rawomp::trace(session ? "session" : "decode", perf_file.c_str());
    const auto perf_total_start = rawperf::Clock::now();
    // 解码各阶段耗时（毫秒），用于在 Android logcat 汇总一行，诊断 OMP 是否生效/热点在哪。
    double dbg_ms_load = 0, dbg_ms_rules = 0, dbg_ms_process = 0, dbg_ms_torgba = 0;


    rtengine::InitialImage* ii = nullptr;
    InitialImageOwner initialOwner;
    rtengine::ProcessingJob* job = nullptr;
    int errorCode = 0;
    bool isRaw = true;

    Glib::ustring ext = getExtension(inputFile);
    if (ext.lowercase()=="jpg" || ext.lowercase()=="jpeg" || ext.lowercase()=="tif"
     || ext.lowercase()=="tiff" || ext.lowercase()=="png") {
        isRaw = false;
    }
    // force_raw：调用方（img_dec 已按内容/EXIF 判定为 RAW）强制按 RAW 解码，忽略上面的扩展名判定。
    // 修复 ARW 等 TIFF-based RAW 被误命名为 .tiff/.jpg 时 isRaw=false → 按普通图读取而解码失败。
    if (force_raw) {
        isRaw = true;
    }

    {
        rawperf::Timer t(perf_file, "load");           // 读文件 + libraw unpack + raw2image
        const auto _s = rawperf::Clock::now();
        ii = rtengine::InitialImage::load(inputFile, isRaw, &errorCode, nullptr);
        initialOwner.reset(ii);
        dbg_ms_load = rawperf::ms_since(_s);
    }
    rteMemCensus("decode_after_load(InitialImage)");
    if (errorCode) return RawEngineErrorLoadFail;

    if (!ii) return RawEngineErrorLoadFail;

    // Source sessions require an actual RAW decoder, not a suffix-derived flag.
    // Keep legacy decode and V1 sessions compatible with ordinary RGB sources.
    if (session && session->stage == RTE_RAW_SESSION_STAGE_PROPHOTO_SOURCE
        && !dynamic_cast<rtengine::RawImageSource*>(ii->getImageSource())) {
        return -2;
    }

    rtengine::procparams::ProcParams currentParams;

    // 组装上下文
    DecodeCtx ctx;
    ctx.ii = ii;
    ctx.fname = ii->getMetaData()->getFileName();
    ctx.isRaw = isRaw;
    ctx.previewType = (int)scale;

    ctx.extLower = ext.lowercase();
    ctx.make  = ii->getMetaData()->getMake();
    ctx.model = ii->getMetaData()->getModel();
    std::replace(ctx.model.begin(), ctx.model.end(), '_', ' '); // 兼容 "nikon z 7_2"
    ctx.externalDcp = &external_dcp_map();

    {
        rawperf::Timer t(perf_file, "rules");          // 规则匹配 + 参数装配（含 DCP 查找）
        const auto _s = rawperf::Clock::now();
        apply_rules(ctx, currentParams);
        if (session && session->color_pipeline == RTE_COLOR_PIPELINE_SCENE_LINEAR_DNG
            && !apply_scene_linear_params(ctx, currentParams)) {
            return -2;
        }

        // 用户传入镜头参数时，覆盖规则系统设置的镜头校正
        apply_lens_override(lens_params, currentParams);
        dbg_ms_rules = rawperf::ms_since(_s);
    }

    // demosaic 算法覆盖：由解码选项 rte_decode_options.demosaic 决定（DEFAULT=保持规则默认）。
    // 预览可按需选快速算法(如 RCD)压 process 耗时；仅作用于 Bayer，X-Trans 走 xtranssensor.method 不受影响。
    apply_demosaic_override(currentParams, demosaic, perf_file);

    rawperf::Timer geometry_timer(perf_file, "session_geometry_setup");

    // 解码时顺手返回 native 帧尺寸（方向旋转/翻转后、fallback 裁切与预览缩放前），
    // 调用方无需为“原始尺寸”再读一次文件做 metadata 查询。
    if (native_width) *native_width = 0;
    if (native_height) *native_height = 0;
    if ((native_width || native_height) && ii && ii->getImageSource()) {
        auto* src = ii->getImageSource();
        const int tr = rtengine::getCoarseBitMask(currentParams.coarse);
        if (auto* raw = dynamic_cast<rtengine::RawImageSource*>(src)) {
            // Same border selection as ImageProcessor::stage_init().
            int border = 0;
            if (src->getSensorType() == rtengine::ST_BAYER) {
                border = currentParams.raw.bayersensor.border;
                if (currentParams.raw.bayersensor.method == RAWParams::BayerSensor::getMethodString(
                        RAWParams::BayerSensor::Method::PIXELSHIFT)) {
                    border = std::max(border, 2);
                }
            } else if (src->getSensorType() == rtengine::ST_FUJI_XTRANS) {
                border = currentParams.raw.xtranssensor.border;
            }
            raw->setBorder(border);
        }
        int nw = 0, nh = 0;
        src->getFullSize(nw, nh, tr);
        if (native_width) *native_width = nw;
        if (native_height) *native_height = nh;
    }
    if (crop_applied) *crop_applied = currentParams.crop.enabled ? 1 : 0;
    if (crop_x) *crop_x = currentParams.crop.enabled ? currentParams.crop.x : 0;
    if (crop_y) *crop_y = currentParams.crop.enabled ? currentParams.crop.y : 0;
    if (fallback_crop_applied) *fallback_crop_applied = 0;
    // 方案A：fallback crop 决策与 scale 无关——统一在 native 分辨率上决策一次，
    // 提升为普通 crop 后交给管线按比例应用（FULL 在 stage_finish 裁；预览先缩后裁）。
    // 所有 scale 下画面比例一致，original_*（crop 后的 FULL 尺寸）跨 scale 稳定。
    bool fallback_decision = false;
    if (!currentParams.crop.enabled && ii && ii->getImageSource()) {
        const auto fname = ii->getMetaData()->getFileName();
        const CropBox cb = read_crop_from_exif(fname);
        if (cb.ok) {
            int sensorW = 0, sensorH = 0;
            get_sensor_full_wh_robust(fname, ii, sensorW, sensorH);
            int dx = 0, dy = 0, dw = 0, dh = 0, dispW = 0, dispH = 0;
            if (sensorW > 0 && sensorH > 0) {
                map_sensor_to_display_roi(read_exif_orientation(fname), sensorW, sensorH,
                                          cb.x, cb.y, cb.w, cb.h, dx, dy, dw, dh, dispW, dispH);
            }
            if (dw > 0 && dh > 0 && native_width && native_height
                && *native_width > 0 && *native_height > 0) {
                // 与 FULL margin-trim 同一套判定（max_delta_px=96 启发式），但在 native
                // 尺寸上评估：FULL 与预览得到一致的裁/不裁结论。
                const int dW = std::abs(*native_width - dw);
                const int dH = std::abs(*native_height - dh);
                if (dW > 0 || dH > 0) {
                    if (!(dW > 96 && dH > 96)) {
                        currentParams.crop.enabled = true;
                        currentParams.crop.fixratio = false;
                        currentParams.crop.x = dx;
                        currentParams.crop.y = dy;
                        currentParams.crop.w = dw;
                        currentParams.crop.h = dh;
                        fallback_decision = true;
                        if (crop_applied) *crop_applied = 1;
                        if (fallback_crop_applied) *fallback_crop_applied = 1;
                        if (crop_x) *crop_x = dx;
                        if (crop_y) *crop_y = dy;
                    }
                }
            }
        }
    }

    // 在报告 original 和创建处理任务前使用同一份有效裁边，避免后续越界截短。
    auto& crop = currentParams.crop;
    if (crop.enabled && native_width && native_height && *native_width > 0 && *native_height > 0) {
        crop.x = std::max(0, crop.x);
        crop.y = std::max(0, crop.y);
        crop.w = std::min(crop.w, *native_width - crop.x);
        crop.h = std::min(crop.h, *native_height - crop.y);
        crop.enabled = crop.w > 0 && crop.h > 0;
        if (crop_applied) *crop_applied = crop.enabled;
        if (crop_x) *crop_x = crop.enabled ? crop.x : 0;
        if (crop_y) *crop_y = crop.enabled ? crop.y : 0;
    }
    // original = FULL 分辨率下 crop 后的输出尺寸：无 crop = native；有 crop = crop 矩形。
    // 必须在 fallback 决策之后计算（决策会启用 crop）。
    if (original_width) *original_width = 0;
    if (original_height) *original_height = 0;
    if (native_width && native_height && *native_width > 0 && *native_height > 0) {
        if (currentParams.crop.enabled) {
            if (original_width) *original_width = currentParams.crop.w;
            if (original_height) *original_height = currentParams.crop.h;
        } else {
            if (original_width) *original_width = *native_width;
            if (original_height) *original_height = *native_height;
        }
    }

    // Preview sizing is applied AFTER rules/lens overrides.
    if (scale != RTE_SCALE_FULL) {
        currentParams.resize.enabled = true;
        currentParams.resize.allowUpscaling = false;
        currentParams.resize.scale = 1.0;
        const int edge = (scale == RTE_SCALE_8K) ? 8000 :
                         (scale == RTE_SCALE_6K) ? 6000 :
                         (scale == RTE_SCALE_4K) ? 4000 :
                         (scale == RTE_SCALE_3K) ? 3000 : 2000;
        currentParams.resize.height = edge;
        currentParams.resize.width = edge;
    }


    // Both Session modes reject unsupported pipelines, without silent fallback.
    if (session && currentParams.icm.workingProfile != "ProPhoto") {
        return -2;
    }
    if (session) {
        // EXIF 兜底裁切（索尼 AspectFrame / DefaultCrop / ActiveArea 等）已在上方
        // native 分辨率统一决策（方案A）：命中即提升为普通 crop，FULL 与预览都在
        // 管线内按比例应用（prepare_session 裁保留平面 / finish 出图）。
        // 这里只保留 legacy V1 会话 finish 期 margin-trim 的兜底记录（决策未提升、
        // crop 仍关闭时）；source 会话不走 margin-trim，裁/不裁与 rte_decode 一致。
        if (!currentParams.crop.enabled && session->stage != RTE_RAW_SESSION_STAGE_PROPHOTO_SOURCE) {
            const auto fname = ii->getMetaData()->getFileName();
            const CropBox cb = read_crop_from_exif(fname);
            session->fallback_crop = cb.ok;
            if (cb.ok) {
                session->crop_x = cb.x; session->crop_y = cb.y;
                session->crop_w = cb.w; session->crop_h = cb.h;
                get_sensor_full_wh_robust(fname, ii, session->sensor_w, session->sensor_h);
                session->orientation = read_exif_orientation(fname);
            }
        }
        session->crop_enabled = currentParams.crop.enabled;
        session->crop_from_fallback = fallback_decision;
    }
    job = rtengine::ProcessingJob::create(ii, currentParams, fast_export);
    geometry_timer.stop();
    if (!job) {
        errors++; 
        std::cerr << "Error creating processing for: " << inputFile << std::endl;
        return errors > 0 ? -2 : 0;
    }

    if (session) {
        rawperf::Timer t(perf_file, "session_prepare");
        // create consumes the job on ALL paths, including exceptions/failure.
        // Source sessions keep their demosaiced data (flush=false) so absolute
        // white balance can re-render at a target white via
        // rte_raw_session_render_at_white without re-decoding.
        session->working.reset(session->stage == RTE_RAW_SESSION_STAGE_PROPHOTO_SOURCE
            ? rtengine::createProPhotoSourceSession(job, errorCode, nullptr, false)
            : rtengine::createWorkingImageSession(job, errorCode, nullptr, true));
        if (!session->working || errorCode) return -2;
        session->initial = std::move(initialOwner);
        // 方案A：记下 FULL 分辨率 crop 后的输出尺寸，finish 据此直接填充 original。
        if (native_width && native_height && *native_width > 0 && *native_height > 0) {
            session->original_width = original_width && *original_width > 0 ? *original_width : *native_width;
            session->original_height = original_height && *original_height > 0 ? *original_height : *native_height;
        }
        return 0;
    }

    rtengine::IImagefloat* resultImage = nullptr;
    std::unique_ptr<rtengine::IImagefloat> resultOwner;
    {
        rawperf::Timer t(perf_file, "process_image"); // 整个 ImageProcessor 流水线（阶段细分见 simpleprocess.cc）
        const auto _s = rawperf::Clock::now();
        resultImage = rtengine::processImage(job, errorCode, nullptr);
        resultOwner.reset(resultImage);
        dbg_ms_process = rawperf::ms_since(_s);
    }
    rteMemCensus("decode_after_processImage", resultImage ? resultImage->getWidth() : 0,
                 resultImage ? resultImage->getHeight() : 0);
    if (!resultImage) {
        errors++; 
        std::cerr << "Error processing: " << inputFile << std::endl;
        return errors > 0 ? -2 : 0;
    }

    // RawTherapee's IImagefloat does not have getRGBA(); implement inline using getScanline().
    errorCode = 0;
    {
        rawperf::Timer t(perf_file, "to_rgba");        // float -> 8bit RGBA 拷贝
        const auto _s_torgba = rawperf::Clock::now();
        errorCode = rawengine_to_rgba(resultImage, buffer, length, width, height);
        dbg_ms_torgba = rawperf::ms_since(_s_torgba);
    }
    rteMemCensus("decode_after_toRGBA");

    // 结果兜底：方案A下 fallback crop 已在管线内应用（见上方 native 决策），
    // 这里不再做 margin-trim；但 FULL 规则 crop 需要在这里实际执行（预览由
    // stage_finish 的 crop 流程处理）。
    if (!errorCode) {
        if (fallback_decision) {
            // native 决策的 fallback crop：FULL 输出直接按 crop 矩形裁。
            if (scale == RTE_SCALE_FULL) {
                int fb_x = 0, fb_y = 0;
                const bool ok = final_fallback_fractional_crop(
                    width ? *width : 0, height ? *height : 0,
                    native_width ? *native_width : 0, native_height ? *native_height : 0,
                    currentParams.crop.x, currentParams.crop.y,
                    currentParams.crop.w, currentParams.crop.h,
                    1 /*coords already display-oriented*/,
                    buffer, length, width, height, 96, &fb_x, &fb_y);
                if (ok && crop_x) *crop_x = fb_x;
                if (ok && crop_y) *crop_y = fb_y;
            } else {
                // 预览：crop 矩形随画面缩放，按输出/native 比例换算坐标。
                const double sx = (native_width && *native_width > 0 && width) ? double(*width) / double(*native_width) : 1.0;
                const double sy = (native_height && *native_height > 0 && height) ? double(*height) / double(*native_height) : 1.0;
                if (crop_x) *crop_x = int(std::lround(currentParams.crop.x * sx));
                if (crop_y) *crop_y = int(std::lround(currentParams.crop.y * sy));
            }
        } else if (currentParams.crop.enabled && scale == RTE_SCALE_FULL) {
            // legacy 规则 crop 的 margin-trim（仅 FULL，与旧行为一致）。
            int fb_x = 0, fb_y = 0;
            const bool applied = rawengine_fallback_crop(ii, currentParams.crop.enabled, buffer, length, width, height,
                                                         &fb_x, &fb_y);
            if (applied) {
                if (crop_x) *crop_x = fb_x;
                if (crop_y) *crop_y = fb_y;
            }
        }
    }
    if (errorCode) { 
        errors++; 
        std::cerr << "Image To RGBA ERROR: " << errorCode << std::endl; 
    }

    initialOwner.reset();
    rteMemCensus("decode_after_decreaseRef(ii)");
    resultOwner.reset();
    rteMemCensus("decode_after_deleteResultImage");

    {
        // 整个 rawengine_decode 的总耗时，作为各阶段之和的对账基准
        char extra[128];
        std::snprintf(extra, sizeof(extra), "width=%d height=%d", width ? *width : 0, height ? *height : 0);
        rawperf::log_stage(perf_file, "decode_total",
                           rawperf::ms_since(perf_total_start), extra);
    }

#if defined(__ANDROID__)
    // 一行汇总打到 logcat（plain.log 可见），诊断 OMP 是否生效与各阶段热点。
    // omp_max=运行时可用线程数（受 omp_set_num_threads(4) 限制）、omp_procs=设备逻辑核数。
    {
        int omp_max = 1, omp_procs = 1;
#if defined(_OPENMP)
        omp_max = omp_get_max_threads();
        omp_procs = omp_get_num_procs();
#endif
        __android_log_print(ANDROID_LOG_INFO, "RTE_DECODE_PERF",
            "decode %dx%d total=%.0fms load=%.0f rules=%.0f process=%.0f to_rgba=%.0f omp_max=%d omp_procs=%d",
            width ? *width : 0, height ? *height : 0,
            rawperf::ms_since(perf_total_start),
            dbg_ms_load, dbg_ms_rules, dbg_ms_process, dbg_ms_torgba,
            omp_max, omp_procs);
    }
#endif

    return errors > 0 ? -2 : 0;
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_decode(const char* filename, const rte_decode_options* options, rte_image_buffer* out)

{
    if (!out) return -1;
    std::memset(out, 0, sizeof(*out));
    if (!filename || !*filename) return -1;
    try {
    std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
    if (options && options->struct_size < static_cast<int>(sizeof(*options))) return -1;
    if (options && options->lens
        && options->lens->struct_size < static_cast<int>(sizeof(rte_lens_options))) return -1;

    // 选项归一化：options 为 NULL 时走 { FULL, 无镜头校正, 默认去马赛克 }
    rte_scale_mode scale = RTE_SCALE_FULL;
    const rte_lens_options* lens = nullptr;
    int demosaic = RTE_DEMOSAIC_DEFAULT;
    int force_raw = 0;
    if (options) {
        scale = options->scale;
        lens  = options->lens;
        // demosaic 字段复用自原 reserved[0]，结构体布局不变；老调用方传 0 即 DEFAULT。
        demosaic = options->demosaic;
        // force_raw：内容是 RAW 但扩展名被误写（如 .tiff）时强制按 RAW 解码。老调用方传 0 = 按扩展名。
        force_raw = options->force_raw;
        // 非法档位回退 FULL，容错调用方传错值
        if (scale != RTE_SCALE_FULL && scale != RTE_SCALE_8K && scale != RTE_SCALE_6K && scale != RTE_SCALE_4K
            && scale != RTE_SCALE_3K && scale != RTE_SCALE_2K) {
            scale = RTE_SCALE_FULL;
        }
    }

    void* buffer = nullptr;
    BufferRelease bufferOwner{buffer};
    int length = 0;
    int width = 0;
    int height = 0;
    int native_width = 0;
    int native_height = 0;
    int crop_applied = 0;
    int crop_x = 0;
    int crop_y = 0;
    int fallback_crop_applied = 0;
    int original_width = 0;
    int original_height = 0;

    rteMemCensus("rte_decode_begin");
    const int ret = rawengine_decode_impl(filename, scale, lens, demosaic, force_raw,
                                          &buffer, &length, &width, &height,
                                          &native_width, &native_height,
                                          &crop_applied, &crop_x, &crop_y,
                                          &fallback_crop_applied,
                                          &original_width, &original_height);
    rteMemCensus("rte_decode_afterImpl", width, height);
    if (ret == 0 && buffer) {
        out->data   = buffer;
        out->size   = length;
        out->width  = width;
        out->height = height;
        out->native_width = native_width > 0 ? native_width : width;
        out->native_height = native_height > 0 ? native_height : height;
        // original 由 decode_impl 根据 crop 矩形给出（FULL 分辨率、crop 后、scale 无关）。
        out->original_width = original_width > 0 ? original_width : out->native_width;
        out->original_height = original_height > 0 ? original_height : out->native_height;
        out->crop_applied = crop_applied ? 1 : 0;
        out->fallback_crop_applied = fallback_crop_applied ? 1 : 0;
        out->crop_x = crop_x;
        out->crop_y = crop_y;
        buffer = nullptr;
        return 0;
    }
    return ret != 0 ? ret : -2;
    } catch (...) { return -2; }
}

// Shared by all session opens and the metadata-only source query. Keep legacy
// return codes (including -2 for an unsupported scale) and ABI5 validation.
static int rawengine_validate_source_options(const rte_decode_options* options)
{
    if (!options) return 0;
    if (options->struct_size < static_cast<int>(sizeof(*options))) return -1;
    if (options->scale != RTE_SCALE_FULL && options->scale != RTE_SCALE_8K && options->scale != RTE_SCALE_6K && options->scale != RTE_SCALE_4K
        && options->scale != RTE_SCALE_3K && options->scale != RTE_SCALE_2K) return -2;
    if (options->demosaic < RTE_DEMOSAIC_DEFAULT || options->demosaic > RTE_DEMOSAIC_NONE
        || (options->force_raw != 0 && options->force_raw != 1)
        || (options->color_pipeline != RTE_COLOR_PIPELINE_LEGACY
            && options->color_pipeline != RTE_COLOR_PIPELINE_SCENE_LINEAR_DNG)
        || options->reserved[0]) return -1;
    const auto* lens = options->lens;
    if (lens && (lens->struct_size < static_cast<int>(sizeof(*lens))
                 || lens->mode < RTE_LENS_OFF || lens->mode > RTE_LENS_MANUAL
                 || (lens->enable_distortion != 0 && lens->enable_distortion != 1)
                 || (lens->enable_vignette != 0 && lens->enable_vignette != 1)
                 || lens->distortion_amount < 0 || lens->distortion_amount > 200
                 || lens->vignette_amount < 0 || lens->vignette_amount > 200)) return -1;
    if (lens && lens->mode == RTE_LENS_MANUAL
        && (!lens->camera_make || !*lens->camera_make
            || !lens->camera_model || !*lens->camera_model
            || !lens->lens_name || !*lens->lens_name)) return -1;
    return 0;
}

extern "C" int RAWENGINE_API rte_raw_source_get_metadata(const char* filename,
                                                          const rte_decode_options* options,
                                                          rte_raw_source_metadata* out)
{
    if (!out) return -1;
    const uint32_t size = out->struct_size;
    if (size > sizeof(out->struct_size)) {
        std::memset(reinterpret_cast<unsigned char*>(out) + sizeof(out->struct_size), 0,
                    std::min<size_t>(size, sizeof(*out)) - sizeof(out->struct_size));
    }
    if (size < sizeof(*out) || !filename || !*filename) return -1;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        const int validation = rawengine_validate_source_options(options);
        if (validation) return validation;
        if (!rtengine::settings) return -2;

        const Glib::ustring inputFile(fname_to_utf8(filename));
        rtengine::RawImage raw(inputFile);
        if (raw.loadRaw(false, 0, true) || !raw.supportsMetadataGeometry()) return -2;
        // Same FramesData metadata provider as ImageSource::getMetaData(), so
        // rule identity does not diverge from decode's EXIF make/model spelling.
        std::unique_ptr<rtengine::FramesMetaData> metadata(
            rtengine::FramesMetaData::fromFile(inputFile));
        if (!metadata || !metadata->hasExif()) return -2;
        DecodeCtx ctx;
        ctx.fname = metadata->getFileName();
        ctx.isRaw = true; // source-session open always forces RAW identification
        ctx.previewType = options ? static_cast<int>(options->scale) : RTE_SCALE_FULL;
        ctx.extLower = getExtension(inputFile).lowercase();
        ctx.make = metadata->getMake();
        ctx.model = metadata->getModel();
        std::replace(ctx.model.begin(), ctx.model.end(), '_', ' ');
        ctx.externalDcp = &external_dcp_map();

        ProcParams params;
        if (!apply_rules(ctx, params, true)) {
            // 尺寸查询只依赖解码几何（border/coarse）。命中规则若需要
            // InitialImage（metadataSafe=false），metadata-only 模式无法执行；
            // 退回解码器默认几何，而不是让整个尺寸查询 fail-closed —— 否则
            // 调用方只能退到 EXIF 尺寸（如 9600x6376），与真实解码尺寸不一致。
            std::fprintf(stderr, "[RawScene] metadata rules not metadata-safe, use decoder defaults path=%s\n", filename);
            params = ProcParams{};
            // 命中规则若需要 InitialImage，无法在 metadata-only 模式执行。尺寸只依赖
            // 解码几何：按机型规则是否显式取消安全边来决定 border，避免 7M4 少 8px /
            // Nikon 多 8px。机型列表与 build_rules() 中 border=0 的规则一一对应。
            static const char* kNoSafetyBorderModels[] = {
                "eos r6m2", "eos r6", "ilce-7m4", "eos 6d", "eos 6d mark ii",
                "eos r5", "eos r8", "ilce-7m3", "eos rp", "ilce-7rm5", "z 7 2",
            };
            const std::string metadata_model = to_lowercase(ctx.model);
            for (const char* model : kNoSafetyBorderModels) {
                if (metadata_model == model) {
                    params.raw.bayersensor.border = 0;
                    params.raw.xtranssensor.border = 0;
                    break;
                }
            }
            params.icm.workingProfile = "ProPhoto"; // 尺寸查询不依赖色彩空间，满足下面的会话契约
        }
        apply_lens_override(options ? options->lens : nullptr, params);
        apply_demosaic_override(params, options ? options->demosaic : 0, inputFile.raw());
        if (params.icm.workingProfile != "ProPhoto") return -2;

        // Exactly stage_init's border/method/coarse selection. computeFullSize
        // owns RAW rotation, Fuji/D1X layout and axis swap rules. Never substitute
        // EXIF crop/output dimensions, and never apply resize/finish geometry.
        int border = 0;
        if (raw.getSensorType() == rtengine::ST_BAYER) {
            border = params.raw.bayersensor.border;
            if (params.raw.bayersensor.method == RAWParams::BayerSensor::getMethodString(
                    RAWParams::BayerSensor::Method::PIXELSHIFT)) {
                border = std::max(border, 2);
            }
        } else if (raw.getSensorType() == rtengine::ST_FUJI_XTRANS) {
            border = params.raw.xtranssensor.border;
        }
        if (border < 0) return -2;
        int width = 0, height = 0;
        rtengine::RawImageSource::computeFullSize(&raw, rtengine::getCoarseBitMask(params.coarse),
                                                width, height, border);
        if (width <= 0 || height <= 0) return -2;
        rte_raw_source_metadata result{};
        result.struct_size = size;
        result.native_width = width;
        result.native_height = height;
        *out = result; // only publish after all fallible operations succeeded
        return 0;
    } catch (...) { return -2; }
}

// Shared validation/open path; source mode requires RAW loading and its own factory.
static int rawengine_session_open(const char* filename,
                                  const rte_decode_options* options,
                                  rte_raw_session** out, rte_raw_session_stage stage)
{
    if (!out) return -1;
    *out = nullptr;
    if (!filename || !*filename) return -1;
    try {
        const std::string perf_file = rawperf::enabled() ? filename : "";
        rawperf::Timer total(perf_file, "session_open");
        rawperf::Timer wait(perf_file, "session_lock_wait");
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        wait.stop();
        const int validation = rawengine_validate_source_options(options);
        if (validation) return validation;
        if (!rtengine::settings) return -2; // init must precede open
        std::unique_ptr<rte_raw_session> session(new rte_raw_session);
        session->stage = stage;
        session->color_pipeline = options ? options->color_pipeline : RTE_COLOR_PIPELINE_LEGACY;
        if (session->color_pipeline != RTE_COLOR_PIPELINE_LEGACY
            && stage != RTE_RAW_SESSION_STAGE_PROPHOTO_SOURCE) return -1;
        const int ret = rawengine_decode_impl(filename, options ? options->scale : RTE_SCALE_FULL,
                                              options ? options->lens : nullptr,
                                              options ? options->demosaic : 0,
                                              stage == RTE_RAW_SESSION_STAGE_PROPHOTO_SOURCE
                                                  ? 1 : (options ? options->force_raw : 0),
                                              nullptr, nullptr, nullptr, nullptr,
                                              &session->native_cache_w, &session->native_cache_h,
                                              nullptr, nullptr, nullptr, nullptr,
                                              &session->original_width, &session->original_height,
                                              session.get());
        if (ret) return ret;
        rawengine_sessions().insert(session.get());
        *out = session.release();
        return 0;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_open(const char* filename,
                                                  const rte_decode_options* options,
                                                  rte_raw_session** out)
{
    return rawengine_session_open(filename, options, out, RTE_RAW_SESSION_STAGE_POST_TRANSFORM);
}

extern "C" int RAWENGINE_API rte_raw_source_session_open(const char* filename,
                                                         const rte_decode_options* options,
                                                         rte_raw_session** out)
{
    return rawengine_session_open(filename, options, out, RTE_RAW_SESSION_STAGE_PROPHOTO_SOURCE);
}

extern "C" int RAWENGINE_API rte_raw_session_get_dimensions(const rte_raw_session* session,
                                                            rte_raw_session_dimensions* out)
{
    if (!out) return -1;
    const uint32_t size = out->struct_size;
    if (size > sizeof(out->struct_size)) {
        std::memset(reinterpret_cast<unsigned char*>(out) + sizeof(out->struct_size), 0,
                    std::min<size_t>(size, sizeof(*out)) - sizeof(out->struct_size));
    }
    if (size < sizeof(*out)) return -1;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!session || !rawengine_sessions().count(session)) return -1;
        const auto g = rtengine::getWorkingImageSessionGeometry(session->working.get());
        out->native_width = g.nativeWidth;
        out->native_height = g.nativeHeight;
        out->retained_width = g.retainedWidth;
        out->retained_height = g.retainedHeight;
        // 方案A：FULL 分辨率 crop 后的最终输出（scale 无关）；无 crop = native。
        out->original_width = session->original_width > 0
            ? uint32_t(session->original_width) : g.nativeWidth;
        out->original_height = session->original_height > 0
            ? uint32_t(session->original_height) : g.nativeHeight;
        out->resolution_scale = g.resolutionScale;
        return 0;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_get_stage(const rte_raw_session* session,
                                                       rte_raw_session_stage* out)
{
    if (!out) return -1;
    *out = RTE_RAW_SESSION_STAGE_UNKNOWN;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!session || !rawengine_sessions().count(session)) return -1;
        *out = session->stage;
        return 0;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_get_white_balance(
    const rte_raw_session* session, const double* target_xy,
    double* as_shot_xy, double* transform)
{
    if (!session || !as_shot_xy || !transform) return -1;
    if (target_xy && (!std::isfinite(target_xy[0]) || !std::isfinite(target_xy[1]))) {
        return -1;
    }
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!rawengine_sessions().count(session)) return -1;
        return rtengine::getWorkingImageSessionWhiteBalance(
                   session->working.get(), target_xy, as_shot_xy, transform)
                   ? 0 : -2;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_neutral_white(
    const rte_raw_session* session, const double* prophoto_rgb, double* white_xy)
{
    if (!session || !prophoto_rgb || !white_xy) return -1;
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(prophoto_rgb[i])) return -1;
    }
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!rawengine_sessions().count(session)) return -1;
        return rtengine::getWorkingImageSessionNeutralWhite(
                   session->working.get(), prophoto_rgb, white_xy)
                   ? 0 : -2;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_get_as_shot_white(const char* filename,
                                                       const rte_decode_options* options,
                                                       double* as_shot_xy)
{
    if (!filename || !*filename || !as_shot_xy) return -1;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        const int validation = rawengine_validate_source_options(options);
        if (validation) return validation;
        if (!rtengine::settings) return -2; // init must precede the call

        // Load RAW metadata/cam_mul only: InitialImage::load unpacks and fills
        // imatrices/cam_mul/DCP inputs WITHOUT demosaic (that is processImage).
        // Force RAW identification to mirror source-session open.
        const Glib::ustring inputFile(fname_to_utf8(filename));
        int errorCode = 0;
        InitialImageOwner initialOwner;
        rtengine::InitialImage* ii =
            rtengine::InitialImage::load(inputFile, true, &errorCode, nullptr);
        initialOwner.reset(ii);
        if (errorCode || !ii) return -2;

        auto* raw = dynamic_cast<rtengine::RawImageSource*>(ii->getImageSource());
        if (!raw) return -2; // not an actual RAW decoder

        // Resolve the SAME DCP/icm the session path uses, so the as-shot white
        // matches rte_raw_session_get_white_balance for the same file/options.
        DecodeCtx ctx;
        ctx.ii = ii;
        ctx.fname = ii->getMetaData()->getFileName();
        ctx.isRaw = true;
        ctx.previewType = options ? static_cast<int>(options->scale) : RTE_SCALE_FULL;
        ctx.extLower = getExtension(inputFile).lowercase();
        ctx.make = ii->getMetaData()->getMake();
        ctx.model = ii->getMetaData()->getModel();
        std::replace(ctx.model.begin(), ctx.model.end(), '_', ' ');
        ctx.externalDcp = &external_dcp_map();

        rtengine::procparams::ProcParams params;
        apply_rules(ctx, params);
        // 场景线性管线：与 source session 同一套 DCP 选取与相机校准，as-shot 与会话一致。
        const bool sceneLinear =
            options && options->color_pipeline == RTE_COLOR_PIPELINE_SCENE_LINEAR_DNG;
        if (sceneLinear && !apply_scene_linear_params(ctx, params)) return -2;
        apply_lens_override(options ? options->lens : nullptr, params);
        // Mirror the session contract: only the ProPhoto working pipeline is
        // supported, so the resolved DCP matches what the render would use.
        if (params.icm.workingProfile != "ProPhoto") return -2;

        raw->setSceneLinearMode(sceneLinear);
        double xy[2] = {0, 0};
        if (!raw->getAsShotWhiteXy(params.icm, xy)) return -2;
        as_shot_xy[0] = xy[0];
        as_shot_xy[1] = xy[1];
        return 0;
    } catch (...) { return -2; }
}

template<size_t N>
static void rawengine_noise_text(char (&out)[N], const std::string& text)
{
    const size_t count = std::min(N - 1, text.size());
    std::memcpy(out, text.data(), count);
    out[count] = '\0';
}

extern "C" int RAWENGINE_API rte_raw_session_get_noise_info(const rte_raw_session* session,
                                                           rte_raw_noise_info* out)
{
    if (!out) return -1;
    const uint32_t size = out->struct_size;
    if (size >= sizeof(out->struct_size)) {
        std::memset(out, 0, std::min(size_t(size), sizeof(*out)));
        out->struct_size = size;
    }
    if (size < sizeof(*out)) return -1;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!session || !rawengine_sessions().count(session)) return -1;
        const auto model = rtengine::getWorkingImageSessionNoiseModel(session->working.get());
        rte_raw_noise_info info{};
        info.struct_size = size;
        switch (model.profileQuality) {
        case rtengine::raw_noise::ProfileQuality::Estimated:
            info.profile_quality = RTE_NOISE_PROFILE_ESTIMATED; break;
        case rtengine::raw_noise::ProfileQuality::Reference:
            info.profile_quality = RTE_NOISE_PROFILE_REFERENCE; break;
        case rtengine::raw_noise::ProfileQuality::Calibrated:
            info.profile_quality = RTE_NOISE_PROFILE_CALIBRATED; break;
        }
        info.profile_matched = model.profile.matched;
        info.working_model_valid = model.valid;
        info.sensor_calibration_valid = model.sensor.valid;
        info.render_metadata_valid = model.renderMetadataValid;
        info.color_matrix_valid = model.colorMatrixValid;
        info.profile_generic = model.profile.generic;
        info.iso = model.iso;
        info.profile_iso = model.profile.iso;
        info.raw_code_scale = model.rawCodeScale;
        for (size_t c = 0; c < 4; ++c) {
            info.reference_a[c] = model.profile.a[c];
            info.reference_b[c] = model.profile.b[c];
            info.decoder_black_dn[c] = model.decoderBlackDN[c];
            info.decoder_white_dn[c] = model.decoderWhiteDN[c];
            info.preprocessing_black_dn[c] = model.preprocessingBlackDN[c];
            info.preprocessing_white_dn[c] = model.preprocessingWhiteDN[c];
            info.preprocessing_scale[c] = model.preprocessingScale[c];
        }
        for (size_t c = 0; c < 3; ++c) {
            info.render_multiplier[c] = model.renderMultiplier[c];
            for (size_t j = 0; j < 3; ++j) {
                info.camera_to_working[c * 3 + j] = model.cameraToWorking[c][j];
            }
        }
        info.baseline_exposure_ev = model.baselineExposureEV;
        info.render_skip = model.renderSkip;
        rawengine_noise_text(info.make, model.make);
        rawengine_noise_text(info.model, model.model);
        rawengine_noise_text(info.profile_make, model.profile.make);
        rawengine_noise_text(info.profile_model, model.profile.model);
        rawengine_noise_text(info.profile_mode, model.profile.mode);
        rawengine_noise_text(info.working_profile, model.workingProfile);
        rawengine_noise_text(info.reason, model.reason);
        rawengine_noise_text(info.profile_reason, model.profileReason);
        rawengine_noise_text(info.reference_reason, model.profile.reason);
        rawengine_noise_text(info.sensor_reason, model.sensor.reason);
        rawengine_noise_text(info.color_reason, model.colorReason);
        rawengine_noise_text(info.fallback, model.fallback);
        std::memcpy(out, &info, sizeof(info));
        return 0;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_get_reference_noise_model(
    const rte_raw_session* session, rte_reference_noise_model* out)
{
    if (!out) return -1;
    const uint32_t size = out->struct_size;
    if (size >= sizeof(out->struct_size)) {
        std::memset(out, 0, std::min(size_t(size), sizeof(*out)));
        out->struct_size = size;
    }
    if (size < sizeof(*out)) return -1;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!session || !rawengine_sessions().count(session)) return -1;
        const auto m = rtengine::getWorkingImageSessionNoiseModel(session->working.get());
        const auto g = rtengine::getWorkingImageSessionGeometry(session->working.get());
        // 方案A：保留平面可能被裁切（EXIF 兜底裁切）——裁切不重采样，逐像素噪声
        // 仍是 native 分辨率的。仅当发生真实重采样（scale != 1 或放大）时才视为
        // resized，否则裁切后的 FULL 会话会误判 reference 不可用。
        const bool resized = !std::isfinite(g.resolutionScale) || g.resolutionScale != 1
            || g.retainedWidth > g.nativeWidth || g.retainedHeight > g.nativeHeight
            || g.nativeWidth <= 0 || g.nativeHeight <= 0;
        const auto r = rtengine::raw_noise::referenceWorkingNoise(m, resized);
        rte_reference_noise_model info{};
        info.struct_size = size;
        info.version = RTE_REFERENCE_NOISE_MODEL_VERSION;
        info.reference_usable = r.referenceUsable;
        info.spatially_resampled = resized || m.renderSkip != 1;
        info.native_width = g.nativeWidth;
        info.native_height = g.nativeHeight;
        info.retained_width = g.retainedWidth;
        info.retained_height = g.retainedHeight;
        info.resolution_scale = g.resolutionScale;
        info.session_stage = session->stage;
        info.render_skip = m.renderSkip;
        info.stage3_gain = r.stage3Gain;
        info.snapshot_hash = rtengine::raw_noise::referenceNoiseHash(m, r,
            {{info.native_width, info.native_height, info.retained_width,
              info.retained_height, info.session_stage}}, g.resolutionScale);
        for (unsigned c = 0; c < 4; ++c) {
            info.normalized_a[c] = r.normalizedA[c];
            info.normalized_b[c] = r.normalizedB[c];
            info.channel_gain[c] = r.gain[c];
        }
        for (unsigned i = 0; i < 3; ++i) for (unsigned j = 0; j < 3; ++j)
            info.camera_to_working[i*3+j] = r.cameraToWorking[i][j];
        rawengine_noise_text(info.reason, r.reason);
        rawengine_noise_text(info.profile_make, m.profile.make);
        rawengine_noise_text(info.profile_model, m.profile.model);
        rawengine_noise_text(info.profile_mode, m.profile.mode);
        rawengine_noise_text(info.working_profile, m.workingProfile);
        std::memcpy(out, &info, sizeof(info));
        return 0;
    } catch (...) { return -2; }
}

static bool rawengine_linear(const rte_raw_session* session, const float*& data,
                              int& width, int& height, size_t& count)
{
    data = rtengine::getWorkingImageSessionLinear(session->working.get(), width, height, count);
    if (!data || width <= 0 || height <= 0) return false;
    const size_t max = std::numeric_limits<size_t>::max();
    if (size_t(width) > max / 3 / sizeof(float) / size_t(height)) return false;
    return count == size_t(width) * size_t(height) * 3;
}

extern "C" int RAWENGINE_API rte_raw_session_get_linear(const rte_raw_session* session,
                                                        rte_linear_rgb_view* view)
{
    if (!view) return -1;
    const uint32_t size = view->struct_size;
    // An undersized caller allocation cannot safely be cleared as a full view.
    if (size < sizeof(*view)) {
        if (size >= sizeof(view->struct_size)) {
            std::memset(view, 0, size);
            view->struct_size = size;
        }
        return -1;
    }
    std::memset(view, 0, sizeof(*view));
    view->struct_size = size;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!session || !rawengine_sessions().count(session)) return -1;
        const float* data = nullptr;
        int width = 0, height = 0;
        size_t count = 0;
        if (!rawengine_linear(session, data, width, height, count)) return -2;
        view->width = static_cast<uint32_t>(width);
        view->height = static_cast<uint32_t>(height);
        view->channels = 3;
        view->data = data;
        view->count = static_cast<uint64_t>(count);
        view->row_stride_bytes = uint64_t(width) * 3 * sizeof(float);
        return 0;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_render_at_white(rte_raw_session* session,
                                                             const double* target_xy,
                                                             rte_linear_rgb_view* view)
{
    if (!view) return -1;
    const uint32_t size = view->struct_size;
    if (size < sizeof(*view)) {
        if (size >= sizeof(view->struct_size)) {
            std::memset(view, 0, size);
            view->struct_size = size;
        }
        return -1;
    }
    std::memset(view, 0, sizeof(*view));
    view->struct_size = size;
    if (!target_xy) return -1;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!session || !rawengine_sessions().count(session)) return -1;
        int width = 0, height = 0;
        size_t count = 0;
        const float* data = rtengine::getWorkingImageSessionReWhite(
            session->working.get(), target_xy, width, height, count);
        if (!data || width <= 0 || height <= 0) return -2;
        const size_t maxv = std::numeric_limits<size_t>::max();
        if (size_t(width) > maxv / 3 / sizeof(float) / size_t(height)) return -2;
        if (count != size_t(width) * size_t(height) * 3) return -2;
        view->width = static_cast<uint32_t>(width);
        view->height = static_cast<uint32_t>(height);
        view->channels = 3;
        view->data = data;
        view->count = static_cast<uint64_t>(count);
        view->row_stride_bytes = uint64_t(width) * 3 * sizeof(float);
        return 0;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_get_color_context(rte_raw_session* session,
                                                               const double* white_xy,
                                                               rte_raw_color_context* out)
{
    if (!out || out->struct_size < sizeof(*out)) return -1;
    const uint32_t size = out->struct_size;
    std::memset(out, 0, sizeof(*out));
    out->struct_size = size;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!session || !rawengine_sessions().count(session)) return -1;
        rtengine::SessionColorContext& c = session->color_context;
        if (!rtengine::getWorkingImageSessionColorContext(session->working.get(), white_xy, c)) return -2;
        out->scene_linear = c.sceneLinear ? 1 : 0;
        for (int i = 0; i < 2; ++i) { out->white_xy[i] = c.whiteXy[i]; out->as_shot_xy[i] = c.asShotXy[i]; }
        for (int i = 0; i < 3; ++i) out->camera_white[i] = c.cameraWhite[i];
        for (int i = 0; i < 9; ++i) out->camera_to_working[i] = c.cameraToWorking[i];
        out->headroom_ev = c.headroomEv;
        // 专有 RAW 取 ppp 机型规则的 BaselineExposure，DNG 取文件标签（见 session_color_context）。
        out->baseline_exposure_ev = c.baselineExposureEv;
        out->baseline_exposure_offset_ev = c.dcp.baseline_exposure_offset;
        out->has_baseline_exposure_offset = c.dcp.has_baseline_exposure_offset ? 1 : 0;
        out->default_black_render = c.dcp.default_black_render;
        out->illuminant_mix = c.dcp.illuminant_mix;
        auto table = [](const rtengine::DCPProfile::HsvTableExport& t, rte_dcp_hsv_table& o) {
            if (t.data.empty()) return;
            o.hue_divisions = uint32_t(t.hue_divisions);
            o.sat_divisions = uint32_t(t.sat_divisions);
            o.val_divisions = uint32_t(t.val_divisions);
            o.srgb_value_encoding = t.srgb_value_encoding ? 1 : 0;
            o.data = t.data.data();
        };
        table(c.dcp.hue_sat_map, out->hue_sat_map);
        table(c.dcp.look_table, out->look_table);
        out->tone_curve_source = uint32_t(c.dcp.tone_curve_source);
        out->tone_curve_count = uint32_t(c.dcp.tone_curve_xy.size() / 2);
        out->tone_curve_xy = c.dcp.tone_curve_xy.empty() ? nullptr : c.dcp.tone_curve_xy.data();
        std::snprintf(out->profile_path, sizeof(out->profile_path), "%s", c.profilePath.c_str());
        return 0;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_finish(rte_raw_session* session,
                                                    const float* edited, uint64_t count,
                                                    rte_image_buffer* out)
{
    if (!out) return -1;
    std::memset(out, 0, sizeof(*out));
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!session || !rawengine_sessions().count(session)) return -1;
        const float* linear = nullptr;
        int width = 0, height = 0;
        size_t expected = 0;
        if (!rawengine_linear(session, linear, width, height, expected)) return -2;
        if ((!edited && count) || (edited && count != expected)
            || count > std::numeric_limits<size_t>::max()) return -1;
        if (edited) {
            for (size_t i = 0; i < expected; ++i) {
                if (!std::isfinite(edited[i])) return -1;
            }
        }
        int error = 0;
        std::unique_ptr<rtengine::IImagefloat> image(rtengine::finishWorkingImageSession(
            session->working.get(), edited, static_cast<size_t>(count), error, nullptr));
        if (!image || error) return -2;
        void* buffer = nullptr;
        BufferRelease bufferOwner{buffer};
        int length = 0;
        const int ret = rawengine_to_rgba(image.get(), &buffer, &length, &width, &height);
        if (ret) return ret;
        bool fallback_applied = false;
        int fallback_x = 0, fallback_y = 0;
        if (session->fallback_crop) {
            fallback_applied = final_fallback_fractional_crop(width, height, session->sensor_w, session->sensor_h,
                session->crop_x, session->crop_y, session->crop_w, session->crop_h,
                session->orientation, &buffer, &length, &width, &height, 96, &fallback_x, &fallback_y);
        }
        out->data = buffer;
        out->size = length;
        out->width = width;
        out->height = height;
        {
            const auto g = rtengine::getWorkingImageSessionGeometry(session->working.get());
            out->native_width = g.nativeWidth > 0 ? g.nativeWidth : width;
            out->native_height = g.nativeHeight > 0 ? g.nativeHeight : height;
        }
        out->crop_applied = (session->crop_enabled || fallback_applied) ? 1 : 0;
        out->fallback_crop_applied = (fallback_applied || session->crop_from_fallback) ? 1 : 0;
        // 方案A：session 的 crop 在管线内应用，输出帧即裁切后的帧——crop 原点为 0；
        // legacy margin-trim（fallback_applied）的偏移是它在输出帧中的实际坐标。
        out->crop_x = fallback_applied ? fallback_x : 0;
        out->crop_y = fallback_applied ? fallback_y : 0;
        // original = open 时记录的 FULL 分辨率 crop 后输出（scale 无关）。
        out->original_width = session->original_width > 0 ? session->original_width : out->native_width;
        out->original_height = session->original_height > 0 ? session->original_height : out->native_height;
        buffer = nullptr;
        return 0;
    } catch (...) { return -2; }
}

extern "C" int RAWENGINE_API rte_raw_session_close(rte_raw_session* session)
{
    if (!session) return 0;
    try {
        std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
        if (!rawengine_sessions().erase(session)) return -1;
        delete session;
        return 0;
    } catch (...) { return -2; }
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_image_buffer_free(rte_image_buffer* buffer) {
    if (!buffer) return 0;
    std::free(buffer->data);
    std::memset(buffer, 0, sizeof(*buffer));
    return 0;
}


#ifdef __cplusplus
extern "C"
#endif
void RAWENGINE_API rte_lens_options_default(rte_lens_options* options) {
    if (!options) return;
    std::memset(options, 0, sizeof(rte_lens_options));
    options->struct_size = (int)sizeof(rte_lens_options);
    options->mode = RTE_LENS_AUTO;
    options->enable_distortion = 1;
    options->enable_vignette = 1;
    options->distortion_amount = 100;
    options->vignette_amount = 100;
}

#ifdef __cplusplus
extern "C"
#endif
void RAWENGINE_API rte_denoise_options_default(rte_denoise_options* options) {
    if (!options) return;
    std::memset(options, 0, sizeof(rte_denoise_options));
    options->struct_size = (int)sizeof(rte_denoise_options);
    // 默认值对齐线上 LibRAWEngine 的 rawengine_denoise_params_default
    options->luminance_detail = 50;
    options->color_amount = 25;
    options->color_detail = 50;
    options->color_smoothness = 50;
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_camera_list(rte_camera_entry** out, int* count) {
    if (out) *out = nullptr;
    if (count) *count = 0;
    if (!out || !count) return -1;
    *out = nullptr;
    *count = 0;

    try {
    std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
    const rtengine::LFDatabase* db = rtengine::LFDatabase::getInstance();
    if (!db) return -1;

    std::vector<rtengine::LFCamera> cams = db->getCameras();
    if (cams.size() > size_t(std::numeric_limits<int>::max())
        || cams.size() > std::numeric_limits<size_t>::max() / sizeof(rte_camera_entry)) return -2;
    int n = (int)cams.size();
    if (n == 0) return 0;

    rte_camera_entry* arr = (rte_camera_entry*)std::calloc(size_t(n), sizeof(rte_camera_entry));
    if (!arr) return -1;
    auto release = [n](rte_camera_entry* p) { rte_camera_list_free(p, n); };
    std::unique_ptr<rte_camera_entry, decltype(release)> owner(arr, release);

    for (int i = 0; i < n; ++i) {
        std::string make = cams[i].getMake().raw();
        std::string model = cams[i].getModel().raw();
        std::string display = cams[i].getDisplayString().raw();
#ifdef _WIN32
        arr[i].make = _strdup(make.c_str());
        arr[i].model = _strdup(model.c_str());
        arr[i].display_name = _strdup(display.c_str());
#else
        arr[i].make = strdup(make.c_str());
        arr[i].model = strdup(model.c_str());
        arr[i].display_name = strdup(display.c_str());
#endif
        if (!arr[i].make || !arr[i].model || !arr[i].display_name) return -2;
    }

    *out = owner.release();
    *count = n;
    return 0;
    } catch (...) { return -2; }
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_camera_list_free(rte_camera_entry* list, int count) {
    if (count < 0) return -1;
    if (!list) return 0;
    for (int i = 0; i < count; ++i) {
        std::free((void*)list[i].make);
        std::free((void*)list[i].model);
        std::free((void*)list[i].display_name);
    }
    std::free(list);
    return 0;
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_lens_list(rte_lens_entry** out, int* count) {
    if (out) *out = nullptr;
    if (count) *count = 0;
    if (!out || !count) return -1;
    *out = nullptr;
    *count = 0;

    try {
    std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());
    const rtengine::LFDatabase* db = rtengine::LFDatabase::getInstance();
    if (!db) return -1;

    std::vector<rtengine::LFLens> lens_list = db->getLenses();
    if (lens_list.size() > size_t(std::numeric_limits<int>::max())
        || lens_list.size() > std::numeric_limits<size_t>::max() / sizeof(rte_lens_entry)) return -2;
    int n = (int)lens_list.size();
    if (n == 0) return 0;

    rte_lens_entry* arr = (rte_lens_entry*)std::calloc(size_t(n), sizeof(rte_lens_entry));
    if (!arr) return -1;
    auto release = [n](rte_lens_entry* p) { rte_lens_list_free(p, n); };
    std::unique_ptr<rte_lens_entry, decltype(release)> owner(arr, release);

    for (int i = 0; i < n; ++i) {
        std::string name = lens_list[i].getLens().raw();
        std::string make = lens_list[i].getMake().raw();
#ifdef _WIN32
        arr[i].name = _strdup(name.c_str());
        arr[i].make = _strdup(make.c_str());
#else
        arr[i].name = strdup(name.c_str());
        arr[i].make = strdup(make.c_str());
#endif
        if (!arr[i].name || !arr[i].make) return -2;
    }

    *out = owner.release();
    *count = n;
    return 0;
    } catch (...) { return -2; }
}

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_lens_list_free(rte_lens_entry* list, int count) {
    if (count < 0) return -1;
    if (!list) return 0;
    for (int i = 0; i < count; ++i) {
        std::free((void*)list[i].name);
        std::free((void*)list[i].make);
    }
    std::free(list);
    return 0;
}


// 原实现主体：EXIF 读取 + lensfun 匹配，返回列表索引（-1 = 未识别）
static int rawengine_detect_lens_impl(const char* filename, int& camera_index, int& lens_index);

#ifdef __cplusplus
extern "C"
#endif
int RAWENGINE_API rte_detect_lens(const char* filename, rte_lens_detection* out) {
    if (!out) return -1;
    out->camera_index = -1;
    out->lens_index   = -1;

    if (!filename || !*filename) return -1;
    try {
    std::lock_guard<std::recursive_mutex> lock(rawengine_mutex());

    int camera_index = -1;
    int lens_index   = -1;
    const int ret = rawengine_detect_lens_impl(filename, camera_index, lens_index);
    out->camera_index = camera_index;
    out->lens_index   = lens_index;
    return ret;
    } catch (...) { return -2; }
}

static int rawengine_detect_lens_impl(const char* filename, int& camera_index, int& lens_index)
{

    camera_index = -1;
    lens_index   = -1;

    const rtengine::LFDatabase* db = rtengine::LFDatabase::getInstance();
    if (!db) return -1;


    // 1. 从 EXIF 读取 make / model / lens / focalLen
    Glib::ustring fname(fname_to_utf8(filename));
    std::string exifMake, exifModel, exifLens;

    try {
        auto img = read_exif_image(fname);
        if (!img.get()) return -1;
        const Exiv2::ExifData& exif = img->exifData();

        auto itMake  = exif.findKey(Exiv2::ExifKey("Exif.Image.Make"));
        auto itModel = exif.findKey(Exiv2::ExifKey("Exif.Image.Model"));
        if (itMake != exif.end())  exifMake  = itMake->toString();
        if (itModel != exif.end()) exifModel = itModel->toString();

        // 镜头名：优先 LensModel，再试 LensInfo 等常见 tag
        auto itLens = exif.findKey(Exiv2::ExifKey("Exif.Photo.LensModel"));
        if (itLens != exif.end()) {
            exifLens = itLens->toString();
        } else {
            // 兜底：遍历找 lensmodel / lenstype 关键字
            for (const auto& md : exif) {
                std::string k = lower_copy(md.key());
                if (k.find("lensmodel") != std::string::npos ||
                    k.find("lenstype") != std::string::npos) {
                    std::string v = md.toString();
                    if (!v.empty() && v != "0" && v != "Unknown") {
                        exifLens = v;
                        break;
                    }
                }
            }
        }
    } catch (...) {
        return -1;
    }

    // trim 空白
    auto trim = [](std::string& s) {
        while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
        size_t p = 0;
        while (p < s.size() && std::isspace((unsigned char)s[p])) ++p;
        if (p > 0) s.erase(0, p);
    };
    trim(exifMake); trim(exifModel); trim(exifLens);

    if (exifMake.empty() || exifModel.empty()) return 0; // EXIF 不足，非错误

    // 2. lensfun 自动匹配
    rtengine::LFCamera matchedCam = db->findCamera(exifMake, exifModel, true);
    if (!matchedCam) return 0;

    std::string matchedCamMake  = matchedCam.getMake().raw();
    std::string matchedCamModel = matchedCam.getModel().raw();

    // 3. 在完整列表中找相机索引
    std::vector<rtengine::LFCamera> allCams = db->getCameras();
    for (int i = 0; i < (int)allCams.size(); ++i) {
        if (allCams[i].getMake().raw()  == matchedCamMake &&
            allCams[i].getModel().raw() == matchedCamModel) {
            camera_index = i;
            break;
        }
    }


    // 4. 镜头匹配
    if (!exifLens.empty()) {
        rtengine::LFLens matchedLens = db->findLens(matchedCam, exifLens, true);
        if (matchedLens) {
            std::string matchedLensName = matchedLens.getLens().raw();
            std::vector<rtengine::LFLens> allLenses = db->getLenses();
            for (int i = 0; i < (int)allLenses.size(); ++i) {
                if (allLenses[i].getLens().raw() == matchedLensName) {
                    lens_index = i;
                    break;
                }
            }
        }
    }

    return 0;
}


void deleteProcParams(std::vector<rtengine::procparams::PartialProfile*>& pparams) {
    for (unsigned int i = 0; i < pparams.size(); i++) {
        pparams[i]->deleteInstance();
        delete pparams[i];
        pparams[i] = NULL;
    }
    return;
}

bool dontLoadCache(int argc, char** argv) {
    for (int iArg = 1; iArg < argc; iArg++) {
        Glib::ustring currParam(argv[iArg]);
#if ECLIPSE_ARGS
        currParam = currParam.substr(1, currParam.length() - 2);
#endif
        if (currParam.length() > 1 && currParam.at(0) == '-' && currParam.at(1) == 'q') {
            return true;
        }
    }
    return false;
}
