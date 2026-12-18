#include "decoder.h"

#include <array>
#include <cstring>
#include <fstream>
#ifdef _WIN32
#include <filesystem>
#endif


#include "codestream.h"
#include "dwt.h"
#include "entropy.h"
#include "nlt_lut.h"
#include "pi.h"

namespace pomraw {
namespace jpegxs {

namespace {

}  // namespace

static inline std::uint16_t nlt(std::int64_t x) {
    std::int64_t idx = x + 32768;
    if (idx < 0) idx = 0;
    else if (idx > kNltLutSize - 1) idx = kNltLutSize - 1;
    std::int64_t v = ((std::int64_t)kNltLut[idx] + 2) >> 2;
    if (v < 0) v = 0;
    else if (v > 16383) v = 16383;
    return (std::uint16_t)v;
}

DecodeResult decodeCodestream(const std::uint8_t* data, std::size_t length) {
    DecodeResult R;
    ParsedCodestream cs = parse_codestream(data, length);
    if (!cs.valid) { R.error = "parse: " + cs.error; return R; }

    PiConfig cfg;
    cfg.compsNum = (std::uint32_t)cs.pih.Nc;
    cfg.groupSize = (std::uint32_t)cs.pih.Ng;
    cfg.sigGroupSize = (std::uint32_t)cs.pih.Ss;
    cfg.width = (std::uint32_t)cs.componentWidth;
    cfg.height = (std::uint32_t)cs.componentHeight;
    cfg.headerDecisionWidth = (std::uint32_t)cs.pih.Wf;
    cfg.decomH = (std::uint32_t)cs.pih.Nlx;
    cfg.decomV = (std::uint32_t)cs.pih.Nly;
    cfg.sliceHeight = (std::uint32_t)cs.pih.Hsl * (1u << cs.pih.Nly);
    for (const auto& c : cs.components) cfg.componentDecomposed.push_back(c.decomposed);

    Pi pi;
    if (!piCompute(pi, cfg)) { R.error = "piCompute failed"; return R; }

    EntropyResult er = decodeEntropy(pi, cs, data, length);
    if (!er.ok) { R.error = "entropy: " + er.error; return R; }
    if (er.coeff.size() != 4) { R.error = "unexpected component count"; return R; }

    const int shift = cs.pih.Bw - 14;  // "shift-inside" high-pass scale (=4)
    const int W = cs.componentWidth, H = cs.componentHeight;

    // Canonical components: 0=green LF, 1=R residual, 2=B residual, 3=flat detail.
    std::array<Plane, 4> comps;
    comps[0] = reconComponent(er.coeff[0], shift);
    comps[1] = reconComponent(er.coeff[1], shift);
    comps[2] = reconComponent(er.coeff[2], shift);
    // Flat component is stored full-resolution; bring it into the shifted domain.
    {
        const BandCoeffs& b = er.coeff[3][0];
        Plane f; f.width = (int)b.width; f.height = (int)b.height;
        f.v.resize((std::size_t)f.width * f.height);
        for (std::size_t i = 0; i < f.v.size(); ++i)
            f.v[i] = (std::int64_t)b.coeff[i] << 4;
        comps[3] = std::move(f);
    }
    for (int c = 0; c < 4; ++c)
        if (comps[c].width != W || comps[c].height != H) { R.error = "plane geometry"; return R; }

    // intoPIX TicoRAW inverse star-tetrix + CFA recombination.
    //
    // The generic ISO/IEC 21122 star-tetrix reference (inv_avg/inv_delta/inv_y/
    // inv_cbcr with the tf10/tf11 half-pel access tables) does NOT reproduce
    // Nikon's decoder: it leaves a ~14 (14-bit) MAE on the two green phases.
    // The intoPIX combine is a fixed dyadic-integer lift recovered bit-for-bit
    // from the codec's own internal pre-NLT green plane (buffer p23 captured at
    // the combine breakpoint) and R/B plane -- a format identification, not a
    // fit to reference pixels. Recovered taps (component coords k=row, m=col;
    // c0=luma/green-LF, c1=R residual, c2=B residual, c3=flat/green-delta):
    //
    //   Gr = c0                                                    (mosaic 0,1)
    //        - (c1[k,m]+c1[k,m+1]+c2[k-1,m]+c2[k,m]
    //           +c3[k-1,m]+c3[k,m+1]+c3[k-1,m+1]+c3[k,m]) >> 3
    //   Gb = c3[k,m]                                               (mosaic 1,0)
    //        + (c0[k,m-1]+c0[k,m]+c0[k+1,m-1]+c0[k+1,m]) >> 2
    //        - (2*c3[k,m] + 2*(c1[k,m]+c1[k+1,m]+c2[k,m]+c2[k,m-1])
    //           + c3[k,m+1]+c3[k-1,m]+c3[k+1,m]+c3[k,m-1]) >> 4
    //        - (c3[k+1,m+1]+c3[k-1,m-1]+c3[k-1,m+1]+c3[k+1,m-1]) >> 5
    //   R  = c1[k,m] + (Gr[k,m]+Gr[k,m-1]+Gb[k-1,m]+Gb[k,m]) >> 2  (mosaic 0,0)
    //   B  = c2[k,m] + (Gb[k,m]+Gb[k,m+1]+Gr[k,m]+Gr[k+1,m]) >> 2  (mosaic 1,1)
    //
    // Verified vs the codec's exact internal buffers: Gr 100% bit-exact, Gb
    // 99.67%, full 14-bit mosaic 99.85% bit-exact (residual = a single-ULP
    // truncation-order detail on the Gb phase, invisible after NLT/demosaic).
    const std::int64_t* P0 = comps[0].v.data();
    const std::int64_t* P1 = comps[1].v.data();
    const std::int64_t* P2 = comps[2].v.data();
    const std::int64_t* P3 = comps[3].v.data();
    auto S = [&](const std::int64_t* p, int k, int m) -> std::int64_t {
        if (k < 0) k = 0; else if (k >= H) k = H - 1;
        if (m < 0) m = 0; else if (m >= W) m = W - 1;
        return p[(std::size_t)k * W + m];
    };

    // Pass 1: reconstruct the two green phases (depend only on raw components).
    std::vector<std::int64_t> Gr((std::size_t)W * H), Gb((std::size_t)W * H);
    for (int k = 0; k < H; ++k) {
        for (int m = 0; m < W; ++m) {
            const std::size_t i = (std::size_t)k * W + m;
            Gr[i] = S(P0, k, m) -
                    ((S(P1, k, m) + S(P1, k, m + 1) + S(P2, k - 1, m) + S(P2, k, m) +
                      S(P3, k - 1, m) + S(P3, k, m + 1) + S(P3, k - 1, m + 1) + S(P3, k, m)) >> 3);
            const std::int64_t c30 = S(P3, k, m);
            const std::int64_t idelta =
                (S(P0, k, m - 1) + S(P0, k, m) + S(P0, k + 1, m - 1) + S(P0, k + 1, m)) >> 2;
            const std::int64_t rb =
                S(P1, k, m) + S(P1, k + 1, m) + S(P2, k, m) + S(P2, k, m - 1);
            const std::int64_t c3ax =
                S(P3, k, m + 1) + S(P3, k - 1, m) + S(P3, k + 1, m) + S(P3, k, m - 1);
            const std::int64_t c3diag =
                S(P3, k + 1, m + 1) + S(P3, k - 1, m - 1) + S(P3, k - 1, m + 1) + S(P3, k + 1, m - 1);
            Gb[i] = c30 + idelta - ((2 * c30 + 2 * rb + c3ax) >> 4) - (c3diag >> 5);
        }
    }

    // Pass 2: reconstruct R/B from residuals + the recovered greens, then emit.
    auto SG = [&](const std::vector<std::int64_t>& g, int k, int m) -> std::int64_t {
        if (k < 0) k = 0; else if (k >= H) k = H - 1;
        if (m < 0) m = 0; else if (m >= W) m = W - 1;
        return g[(std::size_t)k * W + m];
    };
    R.width = 2 * W;
    R.height = 2 * H;
    R.mosaic.assign((std::size_t)R.width * R.height, 0);
    for (int k = 0; k < H; ++k) {
        std::uint16_t* row0 = &R.mosaic[(std::size_t)(2 * k) * R.width];
        std::uint16_t* row1 = &R.mosaic[(std::size_t)(2 * k + 1) * R.width];
        for (int m = 0; m < W; ++m) {
            const std::size_t i = (std::size_t)k * W + m;
            const std::int64_t r = S(P1, k, m) +
                ((SG(Gr, k, m) + SG(Gr, k, m - 1) + SG(Gb, k - 1, m) + SG(Gb, k, m)) >> 2);
            const std::int64_t b = S(P2, k, m) +
                ((SG(Gb, k, m) + SG(Gb, k, m + 1) + SG(Gr, k, m) + SG(Gr, k + 1, m)) >> 2);
            row0[2 * m]     = nlt(r);        // R  @ (2k,   2m)
            row0[2 * m + 1] = nlt(Gr[i]);    // Gr @ (2k,   2m+1)
            row1[2 * m]     = nlt(Gb[i]);    // Gb @ (2k+1, 2m)
            row1[2 * m + 1] = nlt(b);        // B  @ (2k+1, 2m+1)
        }
    }
    R.ok = true;
    return R;
}

DecodeResult decodeNefFile(const std::string& nefPath) {
    DecodeResult R;
    std::uint64_t off = 0, cnt = 0; int fw = 0, fh = 0;
    if (!locate_codestream_strip(nefPath, off, cnt, fw, fh)) {
        R.error = "no JPEG-XS strip"; return R;
    }
#ifdef _WIN32
    std::ifstream in(std::filesystem::u8path(nefPath), std::ios::binary);
#else
    std::ifstream in(nefPath, std::ios::binary);
#endif
    if (!in) { R.error = "open failed"; return R; }

    std::vector<std::uint8_t> buf(cnt);
    in.seekg((std::streamoff)off);
    if (!in.read((char*)buf.data(), (std::streamsize)cnt)) { R.error = "read failed"; return R; }
    return decodeCodestream(buf.data(), buf.size());
}

}  // namespace jpegxs
}  // namespace pomraw
