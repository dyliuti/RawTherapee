#include "dwt.h"

namespace pomraw {
namespace jpegxs {

static Plane bandToPlane(const BandCoeffs& b) {
    Plane p;
    p.width = (int)b.width;
    p.height = (int)b.height;
    p.v.resize((std::size_t)p.width * p.height);
    for (std::size_t i = 0; i < p.v.size(); ++i) p.v[i] = (std::int64_t)b.coeff[i];
    return p;
}

Plane idwtH1D(const Plane& LF, const Plane& HF, int shift, bool lf16) {
    const int nl = LF.width, nh = HF.width, ln = nl + nh, rows = LF.height;
    Plane out;
    out.width = ln;
    out.height = rows;
    out.v.assign((std::size_t)ln * rows, 0);
    for (int r = 0; r < rows; ++r) {
        const std::int64_t* lf = &LF.v[(std::size_t)r * nl];
        const std::int64_t* hf = &HF.v[(std::size_t)r * nh];
        std::int64_t* o = &out.v[(std::size_t)r * ln];
        auto L = [&](int j) -> std::int64_t { return lf16 ? (lf[j] << shift) : lf[j]; };
        auto H = [&](int j) -> std::int64_t { return hf[j] << shift; };
        // even samples
        o[0] = L(0) - ((H(0) + 1) >> 1);
        for (int j = 1; j < nl; ++j) {
            if ((ln & 1) && j == nl - 1)
                o[2 * j] = L(j) - ((H(j - 1) + 1) >> 1);
            else
                o[2 * j] = L(j) - ((H(j - 1) + H(j) + 2) >> 2);
        }
        // odd samples
        for (int j = 0; j < nh; ++j) {
            const std::int64_t le = o[2 * j];
            const int ri_idx = 2 * j + 2;
            if (ri_idx < ln)
                o[2 * j + 1] = H(j) + ((le + o[ri_idx]) >> 1);
            else
                o[2 * j + 1] = H(j) + le;
        }
    }
    return out;
}

Plane horizLow(const std::vector<BandCoeffs>& bands, int shift) {
    Plane cur = bandToPlane(bands[0]);              // 130 wide
    cur = idwtH1D(cur, bandToPlane(bands[1]), shift, /*lf16=*/true);
    for (int b = 2; b <= 5; ++b)
        cur = idwtH1D(cur, bandToPlane(bands[b]), shift, /*lf16=*/false);
    return cur;
}

Plane horizHigh(const std::vector<BandCoeffs>& bands, int shift) {
    return idwtH1D(bandToPlane(bands[6]), bandToPlane(bands[7]), shift, /*lf16=*/true);
}

Plane idwtV(const Plane& LF, const Plane& HF) {
    const int n = LF.height, W = LF.width;
    Plane out;
    out.width = W;
    out.height = 2 * n;
    out.v.assign((std::size_t)W * 2 * n, 0);
    // even rows
    for (int c = 0; c < W; ++c)
        out.at(0, c) = LF.at(0, c) - ((HF.at(0, c) + 1) >> 1);
    for (int i = 1; i < n; ++i)
        for (int c = 0; c < W; ++c)
            out.at(2 * i, c) = LF.at(i, c) - ((HF.at(i - 1, c) + HF.at(i, c) + 2) >> 2);
    // odd rows
    for (int i = 0; i < n; ++i) {
        const int rr = (2 * i + 2 < 2 * n) ? 2 * i + 2 : 2 * i;
        for (int c = 0; c < W; ++c) {
            const std::int64_t le = out.at(2 * i, c);
            const std::int64_t ri = out.at(rr, c);
            out.at(2 * i + 1, c) = HF.at(i, c) + ((le + ri) >> 1);
        }
    }
    return out;
}

Plane reconComponent(const std::vector<BandCoeffs>& bands, int shift) {
    return idwtV(horizLow(bands, shift), horizHigh(bands, shift));
}

}  // namespace jpegxs
}  // namespace pomraw
