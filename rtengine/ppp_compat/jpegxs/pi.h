// JPEG-XS precinct/band geometry ("Pi") for the Nikon TicoRAW profile.
//
// Faithful port of SVT-JPEG-XS Source/Lib/Common/Codec/Pi.c (pi_compute,
// calc_packet_inclusion, calc_precinct_dimension, set_precinct), reduced to the
// decoder-side needs and to the single-precinct-column case Nikon emits (Cw=0).
// It computes, from the PIH parameters, the full band topology: per-component
// band dimensions/positions, the global band interleave order used by the
// entropy packets, per-precinct-type band info (gcli_width / significance_width
// / height), and the packet inclusion table.
//
// SVT assumes non-decomposed (Sd) components are the LAST components; Nikon's
// flat component is at index 2. `PiConfig::componentDecomposed` lets the caller
// state per-component decomposition in codestream order, and the port maps that
// onto SVT's canonical "decomposed-first" layout while remembering the original
// index so WGT gains and the recomposed planes can be mapped back.
#ifndef POMRAW_JPEGXS_PI_H
#define POMRAW_JPEGXS_PI_H

#include <cstdint>
#include <vector>

namespace pomraw {
namespace jpegxs {

constexpr int kMaxBandsPerComponent = 11;  // MAX_DECOMP_V_NUM*MAX_DECOMP_H_NUM
constexpr int kMaxBandLines = 4;
constexpr std::uint8_t kBandNotExist = 0xFF;

enum PrecinctType {
    PRECINCT_NORMAL = 0,       // normal line, normal column
    PRECINCT_NORMAL_LAST = 1,  // normal line, last column
    PRECINCT_LAST_NORMAL = 2,  // last line, normal column
    PRECINCT_LAST = 3,         // last line, last column
    PRECINCT_MAX = 4
};

struct PiBand {
    std::uint32_t bandId = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;       // lines in picture
    std::uint32_t heightLinesNum = 0;  // lines per precinct
    std::uint32_t x = 0, y = 0;
    std::uint8_t gain = 0;
    std::uint8_t priority = 0;
};

struct PiComponent {
    std::uint32_t Sx = 1, Sy = 1;
    std::uint32_t width = 0, height = 0;
    std::uint32_t decomH = 0, decomV = 0;
    std::uint32_t precinctHeight = 0;
    std::uint32_t bandsNum = 0;
    PiBand bands[kMaxBandsPerComponent];
    // Original codestream component index this canonical slot maps back to.
    int origIndex = 0;
};

struct PrecinctBandInfo {
    std::uint32_t width = 0;
    std::uint32_t gcliWidth = 0;
    std::uint32_t significanceWidth = 0;
    std::uint32_t height = 0;  // lines in this precinct
};

struct PiPacket {
    std::uint32_t bandStart = 0;
    std::uint32_t bandStop = 0;
    std::uint32_t lineIdx = 0;
    // Explicit global-band-index list this packet carries, in decode order.
    // Nikon's intoPIX edition packetises one component's sub-band group per
    // packet (not SVT's band-major spans), so the bands a packet covers are not
    // a contiguous [bandStart,bandStop) range in the global interleave order.
    // The entropy decoder iterates this list; bandStart/bandStop are retained
    // only for the SVT-compatible band-major fallback.
    std::vector<std::uint32_t> bandList;
};

struct GlobalBandRef {
    std::uint8_t compId = kBandNotExist;
    std::uint8_t bandId = kBandNotExist;
};

struct Pi {
    std::uint32_t compsNum = 0;
    std::uint32_t width = 0, height = 0;
    std::uint32_t decomH = 0, decomV = 0;
    std::uint32_t bandsNumAll = 0;
    std::uint32_t bandsNumExists = 0;
    std::uint32_t precinctHeight = 0;
    std::uint32_t coeffGroupSize = 0;
    std::uint32_t significanceGroupSize = 0;
    std::uint32_t Sd = 0;
    std::uint32_t sliceHeight = 0;
    std::uint32_t precinctsPerSlice = 0;
    std::uint32_t sliceNum = 0;
    std::uint32_t precinctsLineNum = 0;
    std::uint32_t precinctsColNum = 1;
    std::uint32_t packetsNum = 0;
    bool useShortHeader = true;

    std::vector<PiComponent> components;
    std::vector<GlobalBandRef> globalBandInfo;   // size bandsNumAll
    std::vector<PiPacket> packets;
    // b_info[type][comp][band]
    std::vector<std::vector<std::vector<PrecinctBandInfo>>> pInfo;  // [PRECINCT_MAX][comp][band]
};

struct PiConfig {
    std::uint32_t compsNum = 4;
    std::uint32_t groupSize = 4;         // Ng
    std::uint32_t sigGroupSize = 8;      // Ss
    std::uint32_t width = 0;             // coded component-grid width  (Nikon: Wf/2)
    std::uint32_t height = 0;            // coded component-grid height (Nikon: Hf/2)
    // The intoPIX TicoRAW edition Nikon emits always uses the LONG (7-byte)
    // packet header, independent of SVT's `width*comps < 32752` heuristic.
    // Confirmed from the bitstream oracle on every in-scope body: short-header
    // parsing overruns the per-packet sub-length budget on the smaller Z6III /
    // Z8-crop frames (Wf*comps < 32752 would pick short), while long-header
    // parsing passes the length cross-checks on all ten frames -- including the
    // large Z9 (Wf*comps = 33120) that would pick long either way. The 13
    // edition bytes in the PIH are byte-identical across all bodies, so this is
    // a fixed profile property, not a per-frame decision.
    bool forceLongHeader = true;
    // Full picture width (Wf); retained for reference/diagnostics. Not used for
    // the header decision when forceLongHeader is set. Defaults to `width`.
    std::uint32_t headerDecisionWidth = 0;
    std::uint32_t decomH = 5;            // Nlx
    std::uint32_t decomV = 1;            // Nly
    std::uint32_t sliceHeight = 0;       // Hsl in precinct rows * precinctHeight (see decoder)
    // Per codestream-order component: true if wavelet-decomposed (CDT extra != 0).
    std::vector<bool> componentDecomposed;
    std::uint32_t sx[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    std::uint32_t sy[8] = {1, 1, 1, 1, 1, 1, 1, 1};
};

// Build the geometry. Returns false on malformed configuration.
bool piCompute(Pi& pi, const PiConfig& cfg);

}  // namespace jpegxs
}  // namespace pomraw

#endif  // POMRAW_JPEGXS_PI_H
