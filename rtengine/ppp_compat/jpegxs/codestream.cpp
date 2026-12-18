// JPEG-XS codestream parser implementation. See codestream.h for scope.
#include "codestream.h"

#include <array>
#include <cstring>
#include <fstream>
#ifdef _WIN32
#include <filesystem>
#endif


namespace pomraw {
namespace jpegxs {
namespace {

// Big-endian readers: a JPEG-XS codestream is always big-endian regardless of
// the enclosing TIFF byte order.
inline std::uint16_t be16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}
inline std::uint32_t be32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

// Markers.
constexpr std::uint16_t kSOC = 0xFF10;
constexpr std::uint16_t kEOC = 0xFF11;
constexpr std::uint16_t kPIH = 0xFF12;
constexpr std::uint16_t kCDT = 0xFF13;
constexpr std::uint16_t kWGT = 0xFF14;
constexpr std::uint16_t kNLT = 0xFF16;
constexpr std::uint16_t kCAP = 0xFF50;
constexpr std::uint16_t kSLH = 0xFF20;
constexpr std::uint16_t kSLI = 0xFF21;

}  // namespace

bool locate_codestream_strip(const std::string& nefPath,
                             std::uint64_t& stripOffset,
                             std::uint64_t& stripCount,
                             int& frameWidth,
                             int& frameHeight) {
#ifdef _WIN32
    std::ifstream in(std::filesystem::u8path(nefPath), std::ios::binary);
#else
    std::ifstream in(nefPath, std::ios::binary);
#endif
    if (!in) return false;

    std::array<unsigned char, 8> header{};
    if (!in.read(reinterpret_cast<char*>(header.data()), header.size()))
        return false;
    const bool little = header[0] == 'I' && header[1] == 'I';
    if (!little && !(header[0] == 'M' && header[1] == 'M')) return false;
    const auto word = [little](const unsigned char* b, std::size_t w) {
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < w; ++i) {
            const std::size_t pos = little ? w - 1 - i : i;
            v = (v << 8) | b[pos];
        }
        return v;
    };
    if (word(header.data() + 2, 2) != 42u) return false;
    const auto readAt = [&in](std::uint64_t off, void* dst, std::size_t n) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(off));
        return static_cast<bool>(in.read(reinterpret_cast<char*>(dst), n));
    };
    std::array<unsigned char, 2> cnt{};
    const std::uint64_t ifd0 = word(header.data() + 4, 4);
    if (!readAt(ifd0, cnt.data(), cnt.size())) return false;
    const std::uint64_t n = word(cnt.data(), 2);
    if (n == 0 || n > 512) return false;
    std::vector<unsigned char> entries(n * 12);
    if (!readAt(ifd0 + 2, entries.data(), entries.size())) return false;
    std::vector<std::uint64_t> subs;
    for (std::uint64_t i = 0; i < n; ++i) {
        const unsigned char* e = entries.data() + i * 12;
        if (word(e, 2) != 0x014au || word(e + 2, 2) != 4u) continue;
        const std::uint64_t c = word(e + 4, 4);
        if (c == 0 || c > 16) continue;
        if (c == 1) { subs.push_back(word(e + 8, 4)); continue; }
        std::vector<unsigned char> offs(c * 4);
        if (!readAt(word(e + 8, 4), offs.data(), offs.size())) break;
        for (std::uint64_t k = 0; k < c; ++k)
            subs.push_back(word(offs.data() + k * 4, 4));
    }
    std::uint64_t bestPixels = 0;
    for (std::uint64_t sub : subs) {
        if (!readAt(sub, cnt.data(), cnt.size())) continue;
        const std::uint64_t sc = word(cnt.data(), 2);
        if (sc == 0 || sc > 512) continue;
        std::vector<unsigned char> se(sc * 12);
        if (!readAt(sub + 2, se.data(), se.size())) continue;
        std::uint64_t w = 0, h = 0, comp = 0, strip = 0, count = 0;
        for (std::uint64_t i = 0; i < sc; ++i) {
            const unsigned char* e = se.data() + i * 12;
            const std::uint64_t tag = word(e, 2);
            const std::size_t vw = word(e + 2, 2) == 3 ? 2 : 4;
            const std::uint64_t v = word(e + 8, vw);
            if (tag == 0x0100u) w = v;
            else if (tag == 0x0101u) h = v;
            else if (tag == 0x0103u) comp = v;
            else if (tag == 0x0111u && word(e + 4, 4) == 1) strip = v;
            else if (tag == 0x0117u && word(e + 4, 4) == 1) count = v;
        }
        if (comp != 34713u || strip == 0 || count == 0) continue;
        if (w * h <= bestPixels) continue;
        bestPixels = w * h;
        stripOffset = strip;
        stripCount = count;
        frameWidth = static_cast<int>(w);
        frameHeight = static_cast<int>(h);
    }
    return bestPixels != 0;
}

namespace {

inline int divUp(int a, int b) { return (a + b - 1) / b; }

// Build per-component band geometry. Verified band-count identity for the
// Nikon profile: three decomposed components (2*(Nly - Sy/2) + Nlx + 1 == 8
// each) plus one non-decomposed component (1 band) == 25 == WGT length.
//
// GEOMETRY (pinned from PRO via lldb, 2026-09-11): although CDT reports Sx=Sy=1,
// Nikon's TicoRAW-Bayer edition splits the 2x2 CFA into four QUARTER-resolution
// components of (Wf/2)x(Hf/2). PRO's cr_tico_decoder ctor object carries the
// full frame dims at +0x00/+0x04 and the half dims at +0x08/+0x0c (e.g. Z-9
// 8280x5520 -> comps 4140x2760; Z-8 5408x3608 -> 2704x1804). The four half-res
// planes are woven back 2x2 into the full Wf x Hf mosaic (Cpih=0, no MCT). The
// Sx/Sy=1 fields therefore do NOT denote per-component resolution here; the
// Bayer 2:1 split is implicit in the edition (see henef-pro-decode-path-lldb).
void buildGeometry(ParsedCodestream& cs) {
    const PictureHeader& h = cs.pih;
    // Component sample grid = one CFA quadrant = half the frame in each axis.
    const int compW = h.Wf / 2;
    const int compH = h.Hf / 2;
    cs.componentWidth = compW;
    cs.componentHeight = compH;
    cs.totalBands = 0;
    for (Component& c : cs.components) {
        c.width = compW;
        c.height = compH;
        c.bands.clear();
        if (!c.decomposed) {
            c.bands.push_back(Band{0, 0, c.width, c.height, 0, 0});
        } else {
            const int dv = h.Nly - (c.subsampleY / 2);
            const int nb = 2 * dv + h.Nlx + 1;
            // Provisional band records; exact per-band coefficient extents are
            // resolved against the precinct layout at the coefficient stage.
            for (int b = 0; b < nb; ++b)
                c.bands.push_back(Band{0, 0, c.width, c.height, 0, 0});
        }
        cs.totalBands += static_cast<int>(c.bands.size());
    }
    // Precinct tiling runs over the (half-res) component grid.
    cs.precinctHeight = 1 << h.Nly;
    cs.precinctLineNum = divUp(compH, cs.precinctHeight);
    cs.precinctColNum = h.Cw == 0 ? 1 : divUp(compW, h.Cw);
}

}  // namespace

ParsedCodestream parse_codestream(const std::uint8_t* data, std::size_t length) {
    ParsedCodestream cs;
    if (!data || length < 4 || be16(data) != kSOC) {
        cs.error = "missing SOC marker";
        return cs;
    }
    std::vector<std::uint8_t> cdtRaw, wgtRaw;
    std::size_t o = 0;
    bool sawPih = false;
    while (o + 2 <= length) {
        const std::uint16_t mk = be16(data + o);
        if (mk == kSOC) { o += 2; continue; }
        if (mk == kEOC) break;
        if (o + 4 > length) { cs.error = "truncated marker"; return cs; }
        const std::uint16_t L = be16(data + o + 2);
        if (mk == kSLH || mk == kSLI) {
            if (o + 6 <= length) cs.firstSliceIndex = be16(data + o + 4);
            cs.dataStart = o + 2 + L;
            break;
        }
        if (L < 2 || o + 2 + L > length) { cs.error = "bad segment length"; return cs; }
        const std::uint8_t* seg = data + o + 4;
        const std::size_t segLen = static_cast<std::size_t>(L) - 2;
        if (mk == kCAP) {
            cs.cap.assign(seg, seg + segLen);
        } else if (mk == kPIH) {
            if (segLen < 24) { cs.error = "short PIH"; return cs; }
            PictureHeader& p = cs.pih;
            p.Lcod = be32(seg); p.Ppih = be16(seg + 4); p.Plev = be16(seg + 6);
            p.Wf = be16(seg + 8); p.Hf = be16(seg + 10);
            p.Cw = be16(seg + 12); p.Hsl = be16(seg + 14);
            p.Nc = seg[16]; p.Ng = seg[17]; p.Ss = seg[18]; p.Bw = seg[19];
            p.Fq = seg[20] >> 4; p.Br = seg[20] & 0xF;
            p.Fslc = seg[21] >> 7; p.Ppoc = (seg[21] >> 4) & 7; p.Cpih = seg[21] & 0xF;
            p.Nlx = seg[22] >> 4; p.Nly = seg[22] & 0xF;
            const std::uint8_t cod = seg[23];
            p.Lh = (cod >> 7) & 1; p.Rl = (cod >> 6) & 1;
            p.Qpih = (cod >> 4) & 3; p.Fs = (cod >> 2) & 1; p.Rm = cod & 3;
            if (segLen > 24) p.extra.assign(seg + 24, seg + segLen);
            sawPih = true;
        } else if (mk == kCDT) {
            cdtRaw.assign(seg, seg + segLen);
        } else if (mk == kWGT) {
            wgtRaw.assign(seg, seg + segLen);
        } else if (mk == kNLT) {
            cs.nlt.assign(seg, seg + segLen);
        }
        o += 2 + L;
    }
    if (!sawPih) { cs.error = "no PIH marker"; return cs; }
    if (cs.dataStart == 0) { cs.error = "no slice header"; return cs; }
    // Decode CDT now that Nc is known (3 bytes/component in this edition).
    const int nc = cs.pih.Nc;
    if (nc <= 0 || cdtRaw.empty() || cdtRaw.size() % static_cast<std::size_t>(nc) != 0) {
        cs.error = "bad CDT table";
        return cs;
    }
    const std::size_t rs = cdtRaw.size() / static_cast<std::size_t>(nc);
    for (int c = 0; c < nc; ++c) {
        const std::uint8_t* r = cdtRaw.data() + c * rs;
        Component comp;
        comp.index = c;
        comp.bitDepth = r[0];
        comp.subsampleX = r[1] >> 4;
        comp.subsampleY = r[1] & 0xF;
        comp.extra = rs >= 3 ? r[2] : 0;
        comp.decomposed = comp.extra != 0;
        cs.components.push_back(comp);
    }
    buildGeometry(cs);
    // Assign WGT (gain, priority) pairs to bands in codestream band order.
    const int wgtBands = static_cast<int>(wgtRaw.size() / 2);
    if (wgtBands != cs.totalBands) {
        cs.error = "WGT band count " + std::to_string(wgtBands) +
                   " != geometry " + std::to_string(cs.totalBands);
        return cs;
    }
    int bi = 0;
    for (Component& comp : cs.components) {
        for (Band& band : comp.bands) {
            band.gain = wgtRaw[bi * 2];
            band.priority = wgtRaw[bi * 2 + 1];
            ++bi;
        }
    }
    cs.wgt = std::move(wgtRaw);
    cs.valid = true;
    return cs;
}

}  // namespace jpegxs
}  // namespace pomraw
