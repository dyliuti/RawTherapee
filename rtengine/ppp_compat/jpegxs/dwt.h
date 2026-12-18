// Inverse 5/3 discrete wavelet transform for the Nikon TicoRAW JPEG-XS profile.
//
// Faithful, integer-exact port of the reference reconstruction validated against
// PRO's runtime vertical-IDWT engine (PRO off 0x1558818) via lldb: every
// reconstructed component line matches PRO byte-for-byte. The transform is the
// reversible (integer) 5/3 wavelet with the JPEG-XS "shift-inside" convention:
// high-pass bands (and the coarsest low-pass) are left-shifted by
// SHIFT = Bw - depth before the lifting steps.
//
//   Horizontal: Nlx=5 levels. A component's eight decoded bands cascade as
//     L = idwt1d(band0[130], band1[129], lf16=true)         -> 259
//         idwt1d(L,        band2[259], lf16=false)          -> 517 (odd-len)
//         idwt1d(L,        band3[517], lf16=false)          -> 1035
//         idwt1d(L,        band4[1035],lf16=false)          -> 2070
//         idwt1d(L,        band5[2070],lf16=false)          -> 4140
//     H = idwt1d(band6[2070], band7[2070], lf16=true)       -> 4140
//   Vertical: Nly=1 level. recon = idwt_v(L, H) -> (2*1380) x 4140.
#ifndef POMRAW_JPEGXS_DWT_H
#define POMRAW_JPEGXS_DWT_H

#include <cstdint>
#include <vector>

#include "entropy.h"

namespace pomraw {
namespace jpegxs {

// A dense signed plane, row-major (row * width + col).
struct Plane {
    int width = 0;
    int height = 0;
    std::vector<std::int64_t> v;
    std::int64_t& at(int r, int c) { return v[(std::size_t)r * width + c]; }
    std::int64_t at(int r, int c) const { return v[(std::size_t)r * width + c]; }
};

// One horizontal inverse 5/3 lifting step. LF has `nl` columns, HF has `nh`
// columns (nh == nl or nh == nl-1), `rows` rows each. Returns an (rows x nl+nh)
// plane. `shift` is applied to HF always, and to LF iff `lf16`.
Plane idwtH1D(const Plane& LF, const Plane& HF, int shift, bool lf16);

// Horizontal low-frequency cascade (bands 0..5) for a decomposed component.
Plane horizLow(const std::vector<BandCoeffs>& bands, int shift);

// Horizontal high-frequency reconstruction (bands 6,7).
Plane horizHigh(const std::vector<BandCoeffs>& bands, int shift);

// Vertical inverse 5/3 (Nly=1): LF/HF are (n x W); returns (2n x W).
Plane idwtV(const Plane& LF, const Plane& HF);

// Full 2D reconstruction of a decomposed component (8 bands).
Plane reconComponent(const std::vector<BandCoeffs>& bands, int shift);

}  // namespace jpegxs
}  // namespace pomraw

#endif  // POMRAW_JPEGXS_DWT_H
