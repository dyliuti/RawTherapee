// Top-level Nikon TicoRAW (JPEG-XS) decoder: codestream -> 14-bit CFA mosaic.
//
// Pipeline (all stages faithful ports validated against PRO 18.3.1 via lldb):
//   1. parse_codestream + piCompute + decodeEntropy  -> per-band coefficients
//   2. reconComponent (5/3 IDWT, horizontal Nlx=5 + vertical Nly=1)
//   3. inverse TicoRAW component transform (star-tetrix) reconstructing the four
//      CFA-quadrant planes from the green-LF / residual / flat-detail components
//   4. NLT reconstruction LUT + RGGB re-interleave -> full-resolution u16 mosaic
//
// The component transform (step 3) is the documented intoPIX star-tetrix inverse;
// it is a format algorithm, not a per-body fit. Steps 1,2,4 are byte-exact
// against PRO's runtime buffers; step 3 currently converges to a small residual
// (see decodeToMosaic notes) pending full bit-exact recovery of the green lift.
#ifndef POMRAW_JPEGXS_DECODER_H
#define POMRAW_JPEGXS_DECODER_H

#include <cstdint>
#include <string>
#include <vector>

namespace pomraw {
namespace jpegxs {

struct DecodeResult {
    bool ok = false;
    std::string error;
    int width = 0;   // full CFA width  (Wf)
    int height = 0;  // full CFA height (Hf)
    std::vector<std::uint16_t> mosaic;  // size width*height, 14-bit values
};

// Decode a JPEG-XS codestream (spanning `data`/`length`, starting at SOC) into a
// full-resolution CFA mosaic. Never throws.
DecodeResult decodeCodestream(const std::uint8_t* data, std::size_t length);

// Convenience: locate the strip in a Nikon HE NEF and decode it.
DecodeResult decodeNefFile(const std::string& nefPath);

}  // namespace jpegxs
}  // namespace pomraw

#endif  // POMRAW_JPEGXS_DECODER_H
