// See pi.h. Faithful reduced port of SVT-JPEG-XS Pi.c for the decoder.
#include "pi.h"

#include <algorithm>

namespace pomraw {
namespace jpegxs {
namespace {

inline std::uint32_t divRoundUp(std::uint32_t a, std::uint32_t b) { return (a + b - 1) / b; }

void setPrecinct(const Pi& pi, PrecinctBandInfo& bi, std::uint32_t width, std::uint32_t height) {
    bi.width = width;
    bi.height = height;
    bi.gcliWidth = divRoundUp(width, pi.coeffGroupSize);
    bi.significanceWidth = divRoundUp(bi.gcliWidth, pi.significanceGroupSize);
}

// Nikon intoPIX-edition packet inclusion (single-column). Unlike SVT's
// band-major calc_packet_inclusion, the TicoRAW bitstream packetises one
// component's sub-band GROUP per packet: an LP group (the vertical-lowpass,
// horizontally decomposed to decomH+1 bands) then an HP group (the 2*decomV
// vertical-highpass bands). Packets are emitted group-outer, then in codestream
// component order; a flat (non-decomposed) component contributes its single
// band once per group as successive precinct lines (ypos 0 then 1).
//
// Verified against the wire byte-budget oracle on all ten in-scope frames: for
// Nikon's Nc=4 (3 decomposed + 1 flat), decomH=5, decomV=1 this yields the
// eight packets [c0-LP, c1-LP, flat-L0, c3-LP, c0-HP, c1-HP, flat-L1, c3-HP].
void calcPacketInclusion(Pi& pi) {
    pi.packets.clear();
    const std::uint32_t lpLast = pi.decomH;  // inclusive last band index of LP group

    auto canonicalForCs = [&](int cs) -> int {
        for (std::uint32_t c = 0; c < pi.compsNum; ++c)
            if (pi.components[c].origIndex == cs) return static_cast<int>(c);
        return -1;
    };

    for (int group = 0; group < 2; ++group) {  // 0 = LP group, 1 = HP group
        for (std::uint32_t cs = 0; cs < pi.compsNum; ++cs) {
            const int c = canonicalForCs(static_cast<int>(cs));
            if (c < 0) continue;
            const PiComponent& comp = pi.components[c];
            PiPacket p;
            if (comp.bandsNum == 1) {
                // Flat component: one band, group index doubles as the line.
                if (static_cast<std::uint32_t>(group) >= comp.bands[0].heightLinesNum) continue;
                p.lineIdx = static_cast<std::uint32_t>(group);
                p.bandList.push_back(comp.bands[0].bandId);
            } else {
                p.lineIdx = 0;
                const std::uint32_t b0 = (group == 0) ? 0 : (lpLast + 1);
                const std::uint32_t b1 = (group == 0) ? lpLast : (comp.bandsNum - 1);
                for (std::uint32_t b = b0; b <= b1 && b < comp.bandsNum; ++b)
                    p.bandList.push_back(comp.bands[b].bandId);
            }
            if (!p.bandList.empty()) {
                p.bandStart = p.bandList.front();
                p.bandStop = p.bandList.back() + 1;
                pi.packets.push_back(std::move(p));
            }
        }
    }
    pi.packetsNum = static_cast<std::uint32_t>(pi.packets.size());
}

// Port of calc_precinct_dimension for the single-column case (precinct_width==0).
void calcPrecinctDimension(Pi& pi) {
    pi.precinctsLineNum = divRoundUp(pi.height, 1u << pi.decomV);
    pi.precinctsColNum = 1;
    for (std::uint32_t c = 0; c < pi.compsNum; ++c) {
        for (std::uint32_t b = 0; b < pi.components[c].bandsNum; ++b) {
            const std::uint32_t width = pi.components[c].bands[b].width;
            const std::uint32_t hB = pi.components[c].bands[b].height;
            const std::uint32_t heightNorm = pi.components[c].bands[b].heightLinesNum;
            const std::uint32_t heightLast = hB - (pi.precinctsLineNum - 1) * heightNorm;
            setPrecinct(pi, pi.pInfo[PRECINCT_NORMAL][c][b], width, heightNorm);
            setPrecinct(pi, pi.pInfo[PRECINCT_NORMAL_LAST][c][b], width, heightNorm);
            setPrecinct(pi, pi.pInfo[PRECINCT_LAST_NORMAL][c][b], width, heightLast);
            setPrecinct(pi, pi.pInfo[PRECINCT_LAST][c][b], width, heightLast);
        }
    }
}

}  // namespace

bool piComputeImpl(Pi& pi, const PiConfig& cfg) {
    const std::uint32_t compsNum = cfg.compsNum;
    // Count suppressed-decomposition (flat) comps and build canonical order:
    // decomposed comps first (codestream-relative order preserved), flat last.
    std::vector<int> order;              // canonical slot -> codestream index
    order.reserve(compsNum);
    for (std::uint32_t c = 0; c < compsNum; ++c)
        if (c >= cfg.componentDecomposed.size() || cfg.componentDecomposed[c]) order.push_back(static_cast<int>(c));
    const std::uint32_t compWithDecomp = static_cast<std::uint32_t>(order.size());
    for (std::uint32_t c = 0; c < compsNum; ++c)
        if (c < cfg.componentDecomposed.size() && !cfg.componentDecomposed[c]) order.push_back(static_cast<int>(c));
    const std::uint32_t sd = compsNum - compWithDecomp;

    if (sd > compsNum || cfg.decomV > cfg.decomH || cfg.sliceHeight == 0) return false;

    pi = Pi{};
    pi.compsNum = compsNum;
    pi.coeffGroupSize = cfg.groupSize;
    pi.significanceGroupSize = cfg.sigGroupSize;
    pi.width = cfg.width;
    pi.height = cfg.height;
    pi.decomH = cfg.decomH;
    pi.decomV = cfg.decomV;
    pi.Sd = sd;
    pi.precinctHeight = 1u << pi.decomV;
    pi.sliceHeight = cfg.sliceHeight;
    pi.precinctsPerSlice = divRoundUp(pi.sliceHeight, pi.precinctHeight);
    pi.sliceNum = divRoundUp(pi.height, pi.sliceHeight);
    pi.components.assign(compsNum, PiComponent{});

    pi.bandsNumExists = 0;
    for (std::uint32_t c = 0; c < compsNum; ++c) {
        PiComponent& comp = pi.components[c];
        const int oi = order[c];
        comp.origIndex = oi;
        comp.Sx = cfg.sx[oi];
        comp.Sy = cfg.sy[oi];
        if (comp.Sx < 1 || comp.Sy < 1) return false;
        comp.width = pi.width / comp.Sx;
        comp.height = pi.height / comp.Sy;
        comp.precinctHeight = pi.precinctHeight / comp.Sy;
        if (comp.precinctHeight == 0) return false;
        if (c < compWithDecomp) {
            comp.decomH = pi.decomH;
            if (pi.decomV < (comp.Sy / 2)) return false;
            comp.decomV = pi.decomV - (comp.Sy / 2);
        } else {
            comp.decomH = 0;
            comp.decomV = 0;
        }
        comp.bandsNum = 2 * comp.decomV + comp.decomH + 1;
        if (comp.bandsNum > static_cast<std::uint32_t>(kMaxBandsPerComponent) || comp.bandsNum < 1) return false;
        pi.bandsNumExists += comp.bandsNum;
    }

    pi.bandsNumAll = pi.components[0].bandsNum * compWithDecomp + sd;

    // Band topology / global interleave order.
    const std::uint32_t bandsNumGlobal = 2 * pi.decomV + pi.decomH + 1;
    pi.globalBandInfo.assign(pi.bandsNumAll, GlobalBandRef{});

    for (std::uint32_t c = 0; c < compWithDecomp; ++c) {
        PiComponent& comp = pi.components[c];
        const std::uint32_t bandsToIgnore = bandsNumGlobal - comp.bandsNum;
        const std::uint32_t bandsAtTheEnd = 3 * comp.decomV;
        std::uint32_t bandId = c;
        for (std::uint32_t i = 0; i < comp.bandsNum; ++i) {
            comp.bands[i].bandId = bandId;
            pi.globalBandInfo[bandId].compId = static_cast<std::uint8_t>(c);
            pi.globalBandInfo[bandId].bandId = static_cast<std::uint8_t>(i);
            bandId += compWithDecomp;
            if (bandsToIgnore > 0 && i == (comp.bandsNum - bandsAtTheEnd + 1 - bandsToIgnore))
                bandId += compWithDecomp * bandsToIgnore;
        }
    }
    for (std::uint32_t c = compWithDecomp; c < compsNum; ++c) {
        PiComponent& comp = pi.components[c];
        if (comp.bandsNum != 1) return false;
        const int bandId = static_cast<int>(compWithDecomp * pi.components[0].bandsNum + c - compWithDecomp);
        comp.bands[0].bandId = static_cast<std::uint32_t>(bandId);
        pi.globalBandInfo[bandId].compId = static_cast<std::uint8_t>(c);
        pi.globalBandInfo[bandId].bandId = 0;
    }

    // Per-band dimensions and positions (vertical splits then horizontal-only).
    for (std::uint32_t c = 0; c < compsNum; ++c) {
        PiComponent& comp = pi.components[c];
        std::uint32_t level = comp.bandsNum - 1;
        comp.bands[level].width = comp.width;
        comp.bands[level].height = comp.height;
        comp.bands[level].x = 0;
        comp.bands[level].y = 0;
        for (std::uint32_t dvh = 0; dvh < comp.decomV; ++dvh) {
            if (level < 3) return false;
            PiBand tmp = comp.bands[level];
            const std::uint32_t w2 = tmp.width / 2, w1 = tmp.width - w2;
            const std::uint32_t h2 = tmp.height / 2, h1 = tmp.height - h2;
            comp.bands[level] = PiBand{tmp.bandId, w2, h2, 0, w1, h1, 0, 0};
            comp.bands[level - 1] = PiBand{comp.bands[level - 1].bandId, w1, h2, 0, 0, h1, 0, 0};
            comp.bands[level - 2] = PiBand{comp.bands[level - 2].bandId, w2, h1, 0, w1, 0, 0, 0};
            comp.bands[level - 3] = PiBand{comp.bands[level - 3].bandId, w1, h1, 0, 0, 0, 0, 0};
            level -= 3;
        }
        for (std::uint32_t dh = comp.decomV; dh < comp.decomH; ++dh) {
            if (level < 1) return false;
            PiBand tmp = comp.bands[level];
            const std::uint32_t w2 = tmp.width / 2, w1 = tmp.width - w2;
            comp.bands[level] = PiBand{tmp.bandId, w2, tmp.height, 0, w1, 0, 0, 0};
            comp.bands[level - 1] = PiBand{comp.bands[level - 1].bandId, w1, tmp.height, 0, 0, 0, 0, 0};
            level -= 1;
        }
        for (std::uint32_t l = 0; l < comp.bandsNum; ++l)
            if (comp.bands[l].width == 0 || comp.bands[l].height == 0) return false;

        const std::uint32_t bands2Lines = (comp.decomV == 2) ? 3 : 0;
        std::uint32_t l = 0;
        for (; l < comp.bandsNum - bands2Lines; ++l) comp.bands[l].heightLinesNum = 1;
        for (; l < comp.bandsNum; ++l) comp.bands[l].heightLinesNum = 2;
    }
    for (std::uint32_t c = compWithDecomp; c < compsNum; ++c) {
        for (std::uint32_t l = 0; l < pi.components[c].bandsNum; ++l) {
            pi.components[c].bands[l].heightLinesNum =
                std::min((1u << pi.decomV) >> (pi.components[c].Sy - 1), pi.components[c].height);
        }
    }

    // Allocate pInfo[type][comp][band].
    pi.pInfo.assign(PRECINCT_MAX, {});
    for (int t = 0; t < PRECINCT_MAX; ++t) {
        pi.pInfo[t].assign(compsNum, {});
        for (std::uint32_t c = 0; c < compsNum; ++c)
            pi.pInfo[t][c].assign(pi.components[c].bandsNum, PrecinctBandInfo{});
    }

    calcPacketInclusion(pi);
    const std::uint32_t hdrWidth = cfg.headerDecisionWidth ? cfg.headerDecisionWidth : pi.width;
    pi.useShortHeader = cfg.forceLongHeader ? false
                                            : ((hdrWidth * pi.compsNum) < 32752);
    calcPrecinctDimension(pi);
    return true;
}

bool piCompute(Pi& pi, const PiConfig& cfg) { return piComputeImpl(pi, cfg); }

}  // namespace jpegxs
}  // namespace pomraw
