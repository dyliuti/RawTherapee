set(PROCPARAM_SRCS
    procparams.cc
    params/advanced.cc
    params/locallab.cc
    params/raw.cc
    params/serdes.cc
)

set(RTENGINESOURCEFILES
    # We may override new/delete when memory profiling is enabled
    newdelete.cc

    alpha.cc
    ahd_demosaic_RT.cc
    amaze_demosaic_RT.cc
    aspectratios.cc
    badpixels.cc
    bayer_bilinear_demosaic.cc
    boxblur.cc
    canon_cr3_decoder.cc
    CA_correct_RT.cc
    calc_distort.cc
    camconst.cc
    camera_noise_profiles.cc
    capturesharpening.cc
    cfa_linedn_RT.cc
    ciecam02.cc
    cieimage.cc
    clutstore.cc
    color.cc
    colortemp.cc
    coord.cc
    cplx_wavelet_dec.cc
    curves.cc
    dcp.cc
    dcraw.cc
    dcrop.cc
    demosaic_algos.cc
    dfmanager.cc
    diagonalcurves.cc
    dirpyr_equalizer.cc
    dual_demosaic_RT.cc
    dynamicprofile.cc
    eahd_demosaic.cc
    EdgePreservingDecomposition.cc
    fast_demo.cc
    ffmanager.cc
    filmnegativeproc.cc
    flatcurves.cc
    FTblockDN.cc
    gamutwarning.cc
    gauss.cc
    green_equil_RT.cc
    guidedfilter.cc
    hilite_recon.cc
    histmatching.cc
    hphd_demosaic_RT.cc
    iccjpeg.cc
    iccstore.cc
    iimage.cc
    image16.cc
    image8.cc
    imagedata.cc
    imagedimensions.cc
    imagefloat.cc
    imageio.cc
    imagesource.cc
    improccoordinator.cc
    improcfun.cc
    impulse_denoise.cc
    init.cc
    ipdehaze.cc
    ipgrain.cc
    iplab2rgb.cc
    iplocallab.cc
    iplabregions.cc
    iplocalcontrast.cc
    ipresize.cc
    ipretinex.cc
    ipshadowshighlights.cc
    ipsharpen.cc
    ipsharpenedges.cc
    ipsoftlight.cc
    iptoneequalizer.cc
    iptransform.cc
    ipvibrance.cc
    ipwavelet.cc
    labimage.cc
    lcp.cc
    lensmetadata.cc
    lmmse_demosaic.cc
    loadinitial.cc
    metadata.cc
    munselllch.cc
    myfile.cc
    panasonic_decoders.cc
    pdaflinesfilter.cc
    perspectivecorrection.cc
    PF_correct_RT.cc
    pipettebuffer.cc
    pixelshift.cc
    previewimage.cc
    processingjob.cc
    profilestore.cc
    rawflatfield.cc
    rawimage.cc
    rawimagesource.cc
    rcd_demosaic.cc
    refreshmap.cc
    rt_algo.cc
    rtapp.cc
    raw_engine.cc
    rtlensfun.cc
    rtthumbnail.cc
    shmap.cc
    simpleprocess.cc
    spot.cc
    stdimagesource.cc
    svgrender.cc
    tmo_fattal02.cc
    utils.cc
    vng4_demosaic_RT.cc
    xtrans_demosaic.cc
    ${PROCPARAM_SRCS}
)

if(LENSFUN_HAS_LOAD_DIRECTORY)
    set_source_files_properties(
        rtlensfun.cc PROPERTIES
        COMPILE_DEFINITIONS RT_LENSFUN_HAS_LOAD_DIRECTORY
    )
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "16.0")
    # GCC 16 exits without diagnostics when optimizing this translation unit at -O3.
    set_source_files_properties(
        iplocallab.cc PROPERTIES
        COMPILE_FLAGS "-O0"
    )
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "12.0")
    # procparams.cc takes a long time to compile with optimizations starting
    # with GCC 12.1 due to PTA (see issue #6548)
    get_source_file_property(PROCPARAMS_COMPILE_OPTIONS procparams.cc COMPILE_OPTIONS)
    if(PROCPARAMS_COMPILE_OPTIONS STREQUAL "NOTFOUND")
        set(PROCPARAMS_COMPILE_OPTIONS "")
    else()
        set(PROCPARAMS_COMPILE_OPTIONS "${PROCPARAMS_COMPILE_OPTIONS};")
    endif()
    set(PROCPARAMS_COMPILE_OPTIONS "${PROCPARAMS_COMPILE_OPTIONS}-fno-tree-pta")

    set_source_files_properties(
        procparams.cc PROPERTIES
        COMPILE_OPTIONS ${PROCPARAMS_COMPILE_OPTIONS}
    )
endif()

# SVG rendering (svgrender.cc) is only used by the desktop GUI and requires an
# SVG backend (librsvg/lunasvg). The raw engine never calls it, so drop it from
# RAWENGINE_ONLY builds to avoid pulling an SVG backend on Android.
if(RAWENGINE_ONLY)
    list(REMOVE_ITEM RTENGINESOURCEFILES svgrender.cc)
endif()

# ppp(pomraw) 机型规则（场景线性管线的电平与 BaselineExposure），见 ppp_compat/README.md。
file(GLOB POMRAW_COMPAT_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/ppp_compat/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/ppp_compat/*.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/ppp_compat/generated/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/ppp_compat/jpegxs/*.cpp)
list(APPEND RTENGINESOURCEFILES ${POMRAW_COMPAT_SOURCES})
add_library(rtengine STATIC "${RTENGINESOURCEFILES}")
target_include_directories(rtengine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/ppp_compat
    ${CMAKE_CURRENT_SOURCE_DIR}/ppp_compat/include)

add_dependencies(rtengine UpdateInfo)

target_include_directories(rtengine
    PUBLIC
        # Other libraries should use #include "rtengine/header.h"
        ${PROJECT_SOURCE_DIR}
    PRIVATE
        # Subdirectories that are not libraries themselves should be included
        # like #include "your_subdirectory/header.h"
        ${CMAKE_CURRENT_SOURCE_DIR}
)
# UpdateInfo creates "rtgui/version.h"
target_include_directories(rtengine BEFORE PUBLIC ${CMAKE_BINARY_DIR})

if(EXTRA_INCDIR)
    target_include_directories(rtengine PUBLIC "${EXTRA_INCDIR}")
endif()

rt_setup_target(rtengine)
target_compile_options(rtengine PRIVATE ${RTENGINE_CXX_FLAGS})

if(WITH_BENCHMARK)
    target_compile_definitions(rtengine PUBLIC "BENCHMARK")
endif()

target_link_libraries(rtengine
    PUBLIC
        # When linking against RT's version of libraw, there will be linking
        # issues for jpeg and zlib if libraw is not linked before them.
        External::LibRaw
        External::cjson
        External::jpeg_ijg
        External::klt
        fmt::fmt
        PkgConfig::CAIROMM
        PkgConfig::EXIV2
        PkgConfig::EXPAT
        PkgConfig::FFTW3F
        PkgConfig::GIOMM
        PkgConfig::GLIBMM
        PkgConfig::IPTCDATA
        PkgConfig::LCMS
        PkgConfig::LENSFUN
        PNG::PNG
        TIFF::TIFF
        ZLIB::ZLIB
        ${EXTRA_LIB}
)

if(NOT RAWENGINE_ONLY)
    target_link_libraries(rtengine PUBLIC PkgConfig::GTKMM)
endif()

# Atomic is required in some builds: #6821
if(ATOMIC_FOUND)
    target_link_libraries(rtengine PUBLIC ${ATOMIC_LIBRARIES})
endif()

if(JXL_FOUND)
    target_link_libraries(rtengine PUBLIC PkgConfig::JXL)
    if (JXLTHREADS_FOUND)
        target_link_libraries(rtengine PUBLIC PkgConfig::JXLTHREADS)
    endif()
endif()

if(OpenMP_CXX_FOUND)
    target_link_libraries(rtengine PUBLIC OpenMP::OpenMP_CXX)
endif()

if(ANDROID)
    # init.cc 用 __android_log_print 记录可选 store 初始化失败 (RTE_INIT)，符号在 liblog。
    target_link_libraries(rtengine PUBLIC log)
endif()


if(NOT RAWENGINE_ONLY)
    if("${SVG_BACKEND}" STREQUAL "librsvg")
        target_link_libraries(rtengine PUBLIC PkgConfig::RSVG)
        target_compile_definitions(rtengine PUBLIC "SVG_BACKEND_RSVG")
    elseif("${SVG_BACKEND}" STREQUAL "lunasvg")
        if(WITH_SYSTEM_LUNASVG)
            target_link_libraries(rtengine PUBLIC PkgConfig::LUNASVG)
        else()
            target_link_libraries(rtengine PUBLIC lunasvg::lunasvg)
        endif()
        target_compile_definitions(rtengine PUBLIC "SVG_BACKEND_LUNASVG")
    else()
        message(FATAL_ERROR "Unknown SVG rendering backend")
    endif()
endif()

if(TCMALLOC_FOUND)
    target_compile_definitions(rtengine PUBLIC "RT_USING_TCMALLOC")
endif()

if(WITH_TRACY_PROFILER)
    target_link_libraries(rtengine PUBLIC Tracy::TracyClient)
    target_compile_definitions(rtengine PUBLIC "RT_TRACING_ENABLE")

    if(WITH_TRACY_MEMORY_PROFILING)
        if(TCMALLOC_FOUND AND NOT WITH_TRACY_ON_DEMAND)
            message(SEND_ERROR "-DWITH_TRACY_ON_DEMAND=ON is required for memory profiling with tcmalloc")
        endif()
        target_compile_definitions(rtengine PUBLIC "WITH_TRACY_MEMORY_PROFILING")
    endif()
endif()

# It may be nice to store library version too
if(BUILD_SHARED_LIBS)
    install(TARGETS rtengine DESTINATION "${LIBDIR}")
endif()

set(CAMCONSTSFILE "camconst.json")
install(FILES ${CAMCONSTSFILE} DESTINATION "${DATADIR}" PERMISSIONS OWNER_WRITE OWNER_READ GROUP_READ WORLD_READ)

# ===== rawengine-cli =====
# These rtgui source files are compiled directly into rawengine-cli to
# satisfy unresolved references from librtengine.a (Options, MultiLangMgr,
# EditSubscriber, EditDataProvider) without pulling in the full GUI module.
set(RAWENGINE_CLI_GUI_STUBS
    ${CMAKE_SOURCE_DIR}/rtgui/options.cc
    ${CMAKE_SOURCE_DIR}/rtgui/multilangmgr.cc
    ${CMAKE_SOURCE_DIR}/rtgui/editcallbacks.cc
    ${CMAKE_SOURCE_DIR}/rtgui/pathutils.cc
    ${CMAKE_SOURCE_DIR}/rtgui/paramsedited.cc
)

if(NOT RAWENGINE_ONLY)
add_executable(rawengine-cli
    rawengine-cli/main-cli.cc
    ${RAWENGINE_CLI_GUI_STUBS}
)
target_include_directories(rawengine-cli PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/rtgui   # for generated version.h
)
target_compile_definitions(rawengine-cli PRIVATE RAWENGINE_EXPORTS)
target_link_libraries(rawengine-cli rtengine)
install(TARGETS rawengine-cli DESTINATION "${BINDIR}")
endif()

# raw_engine.cc is compiled as part of the static rtengine lib;
# define RAWENGINE_EXPORTS so that RAWENGINE_API expands to dllexport
# (instead of dllimport) on Windows.
set_source_files_properties(raw_engine.cc PROPERTIES
    COMPILE_DEFINITIONS "RAWENGINE_EXPORTS"
)

# Three-digit library version (Windows file properties / macOS Mach-O + Info.plist).
# Override with -DRAWENGINE_VERSION_MAJOR=1 -DRAWENGINE_VERSION_MINOR=2 -DRAWENGINE_VERSION_PATCH=3
set(RAWENGINE_VERSION_MAJOR 1 CACHE STRING "RawEngine major version")
set(RAWENGINE_VERSION_MINOR 1 CACHE STRING "RawEngine minor version")
set(RAWENGINE_VERSION_PATCH 2 CACHE STRING "RawEngine patch version")
set(RAWENGINE_VERSION "${RAWENGINE_VERSION_MAJOR}.${RAWENGINE_VERSION_MINOR}.${RAWENGINE_VERSION_PATCH}")
message(STATUS "RawEngine version: ${RAWENGINE_VERSION}")

# ===== rawengine.dll — shared library for cross-compiler (MSVC) integration =====
#
# Exposes only the public C API (RAWENGINE_API functions from raw_engine.h).
# raw_engine.cc is compiled directly into this target (with RAWENGINE_EXPORTS)
# so the linker sees the dllexport-decorated symbols and creates export entries.
# The rest of rtengine is pulled in by linking librtengine.a.
#
# MSVC upper-level projects link against the generated rawengine.lib import lib
# (produced alongside rawengine.dll by the installer/build.sh post-build step).
if(RAWENGINE_STATIC)
add_library(rawengine STATIC
    raw_engine.cc
    ${RAWENGINE_CLI_GUI_STUBS}
)
else()
add_library(rawengine SHARED
    raw_engine.cc               # compiled fresh with RAWENGINE_EXPORTS → dllexport
    ${RAWENGINE_CLI_GUI_STUBS}  # resolve Options/MultiLangMgr/etc. references
)
endif()
add_dependencies(rawengine UpdateInfo)
target_include_directories(rawengine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/rtgui       # for generated version.h
)
if(NOT WITH_SYSTEM_LIBRAW)
    target_include_directories(rawengine PRIVATE "${CMAKE_SOURCE_DIR}/external/libraw")
endif()
# Define RAWENGINE_EXPORTS so RAWENGINE_API → __declspec(dllexport) for this target.
# RAWENGINE_STATIC instead blanks the macro (no DLL boundary) and is propagated to
# consumers so they never emit __declspec(dllimport) against a static archive.
if(RAWENGINE_STATIC)
    target_compile_definitions(rawengine PUBLIC
        RAWENGINE_STATIC
        "RAWENGINE_VERSION_STRING=\"${RAWENGINE_VERSION}\""
    )
else()
    target_compile_definitions(rawengine PRIVATE
        RAWENGINE_EXPORTS
        "RAWENGINE_VERSION_STRING=\"${RAWENGINE_VERSION}\""
    )
endif()
if(RAWENGINE_STATIC)
    set_target_properties(rawengine PROPERTIES
        OUTPUT_NAME "RawEngine"
        POSITION_INDEPENDENT_CODE ON
    )
else()
    # Emit a lib-prefixed shared library on every platform
    # (libtherapee.so / libtherapee.dll / libtherapee.dylib) so the file name
    # matches the embedded SONAME / install-name / import-lib name. This is
    # required on Android (APK only loads lib*.so) and keeps naming consistent
    # on desktop. IMPORT_PREFIX makes the Windows import lib libtherapee.lib too.
    set_target_properties(rawengine PROPERTIES
        OUTPUT_NAME "therapee"
        PREFIX "lib"
        IMPORT_PREFIX "lib"
        POSITION_INDEPENDENT_CODE ON
    )
endif()

# Windows: VERSIONINFO resource so Explorer Properties -> Details shows the RawEngine version
# macOS: Mach-O current_version + embedded Info.plist (otool -L / mdls)
if(NOT RAWENGINE_STATIC)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/therapee.rc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/therapee.rc"
        @ONLY
    )
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/therapee_Info.plist.in"
        "${CMAKE_CURRENT_BINARY_DIR}/therapee_Info.plist"
        @ONLY
    )
    if(WIN32)
        target_sources(rawengine PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/therapee.rc")
    elseif(APPLE)
        target_link_options(rawengine PRIVATE
            "LINKER:-current_version,${RAWENGINE_VERSION}"
            "LINKER:-compatibility_version,${RAWENGINE_VERSION_MAJOR}.0.0"
            "LINKER:-sectcreate,__TEXT,__info_plist,${CMAKE_CURRENT_BINARY_DIR}/therapee_Info.plist"
        )
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/therapee_Info.plist"
            DESTINATION "${BINDIR}"
            RENAME "therapee.plist"
        )
    endif()
endif()
# Link against the static rtengine lib to resolve all engine symbols called by
# raw_engine.cc. Only the dllexport-marked functions become DLL exports.
target_link_libraries(rawengine PRIVATE rtengine)
if(ANDROID AND NOT RAWENGINE_STATIC)
    # Keep bundled static dependencies (libjpeg/libtiff/etc.) internal: ImgDecodec
    # is the single JPEG/TIFF provider in the Android app.
    target_link_options(rawengine PRIVATE "LINKER:--exclude-libs,ALL")
endif()
install(TARGETS rawengine DESTINATION "${BINDIR}")

option(BUILD_RTE_COLD_OPEN_PROBE "Build the standalone RAW source cold-open probe" OFF)
if(BUILD_RTE_COLD_OPEN_PROBE)
    add_executable(rte_cold_open_probe ../tests/rte_cold_open_probe.cpp)
    target_include_directories(rte_cold_open_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_features(rte_cold_open_probe PRIVATE cxx_std_17)
    target_link_libraries(rte_cold_open_probe PRIVATE rawengine)
    if(RAWENGINE_STATIC AND RAWENGINE_ONLY AND APPLE)
        find_library(RTE_PROBE_GLIB_ARCHIVE NAMES libglib-2.0.a)
        find_library(RTE_PROBE_GOBJECT_ARCHIVE NAMES libgobject-2.0.a)
        if(RTE_PROBE_GLIB_ARCHIVE AND RTE_PROBE_GOBJECT_ARCHIVE)
            # As in the macOS archive packager: run GLib/GObject initializers
            # before rawengine's C++ globals. Applies only to the probe.
            target_link_options(rte_cold_open_probe PRIVATE
                "LINKER:-force_load,${RTE_PROBE_GLIB_ARCHIVE}"
                "LINKER:-force_load,${RTE_PROBE_GOBJECT_ARCHIVE}")
            get_filename_component(_probe_dep_lib_dir "${RTE_PROBE_GLIB_ARCHIVE}" DIRECTORY)
            target_link_directories(rte_cold_open_probe PRIVATE "${_probe_dep_lib_dir}")
        endif()
    endif()
endif()

option(BUILD_CAMERA_NOISE_PROFILES_TEST "Build standalone reference camera noise tests" OFF)
if(BUILD_CAMERA_NOISE_PROFILES_TEST)
    enable_testing()
    add_executable(camera_noise_profiles_test
        ../tests/camera_noise_profiles_test.cpp
        camera_noise_profiles.cc
    )
    target_include_directories(camera_noise_profiles_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(camera_noise_profiles_test PROPERTIES
        CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    add_test(NAME camera_noise_profiles COMMAND camera_noise_profiles_test)
endif()

option(BUILD_RTE_WB_PROBE "Build the V7 RAW white-balance probe" OFF)
if(BUILD_RTE_WB_PROBE)
    # Same rtgui stubs rawengine-cli needs to satisfy librtengine.a references
    # (Options, MultiLangMgr, EditSubscriber, EditDataProvider).
    add_executable(rte_wb_probe
        ../tests/rte_wb_probe.cpp
        ${CMAKE_SOURCE_DIR}/rtgui/options.cc
        ${CMAKE_SOURCE_DIR}/rtgui/multilangmgr.cc
        ${CMAKE_SOURCE_DIR}/rtgui/editcallbacks.cc
        ${CMAKE_SOURCE_DIR}/rtgui/pathutils.cc
        ${CMAKE_SOURCE_DIR}/rtgui/paramsedited.cc
    )
    target_include_directories(rte_wb_probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_BINARY_DIR}/rtgui)
    target_compile_definitions(rte_wb_probe PRIVATE RAWENGINE_EXPORTS)
    set_target_properties(rte_wb_probe PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    # Static-deps builds (RAWENGINE_ONLY) resolve bare -lintl from the bundled
    # deps; full RawTherapee builds use homebrew (dynamic) glib/intl.
    if(RAWENGINE_ONLY AND EXISTS "${CMAKE_SOURCE_DIR}/installer/output_mac_deps/macos-arm64/lib")
        target_link_directories(rte_wb_probe PRIVATE
            ${CMAKE_SOURCE_DIR}/installer/output_mac_deps/macos-arm64/lib)
    endif()
    target_link_libraries(rte_wb_probe rtengine)
endif()

