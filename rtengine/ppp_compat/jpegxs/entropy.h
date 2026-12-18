// JPEG-XS entropy decode + inverse quantization for the Nikon TicoRAW profile.
//
// Faithful port of SVT-JPEG-XS Source/Lib/Decoder/Codec/Packing.c
// (unpack_precinct + the four GCLI unpackers + unpack_data + unpack_sign),
// EncDec.c (compute_truncation), and Dequant.c/Precinct.c (inv_quant + inv_sign),
// specialized to the single-precinct-column case Nikon emits (Cw=0).
//
// The decoder walks every slice of the codestream: it consumes each 6-byte SLH,
// then decodes that slice's precinct-lines into per-(component,band) full-height
// coefficient planes. Vertical prediction reads the immediately-preceding
// coefficient row of the same band (equivalently SVT's prec_top last line); the
// first precinct-line of a slice never uses vertical prediction (prec_top NULL).
// After each precinct is unpacked its rows are dequantized + sign-resolved with
// the truncation position (gtli) computed from that precinct's quantization /
// refinement, exactly as inv_precinct_calculate_data does.
//
// SVT's per-sub-packet length cross-checks (gcli_len / data_len / sign_len vs
// the bytes actually consumed, plus the precinct padding check) are retained as
// the correctness ORACLE: on a well-formed frame with correct geometry/band
// order they hold; a mismatch signals a geometry or bit-layout error.
#ifndef POMRAW_JPEGXS_ENTROPY_H
#define POMRAW_JPEGXS_ENTROPY_H

#include <cstdint>
#include <string>
#include <vector>

#include "codestream.h"
#include "pi.h"

namespace pomraw {
namespace jpegxs {

// Decoded coefficients for one band: signed values in raster order
// (row * width + col), height rows of `width` columns.
struct BandCoeffs {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::int16_t> coeff;  // size width*height
};

// Entropy-stage output, indexed by canonical Pi component then Pi band.
// coeff[c][b] is a fully dequantized, sign-resolved band plane. Map a canonical
// component slot back to its codestream index via pi.components[c].origIndex.
struct EntropyResult {
    std::vector<std::vector<BandCoeffs>> coeff;  // [comp][band]
    bool ok = false;
    std::string error;
    // Diagnostics from the sub-packet length oracle (0 on a clean decode).
    std::uint64_t oracleMismatches = 0;
    std::uint32_t precinctsDecoded = 0;
};

// Decode the entropy-coded payload. `data`/`length` span the whole codestream
// (from SOC); `cs.dataStart` points at the first entropy byte after the first
// SLH — the decoder re-reads that SLH and every subsequent one. `pi` is the
// geometry from piCompute for this frame.
EntropyResult decodeEntropy(const Pi& pi, const ParsedCodestream& cs,
                            const std::uint8_t* data, std::size_t length);

}  // namespace jpegxs
}  // namespace pomraw

#endif  // POMRAW_JPEGXS_ENTROPY_H
