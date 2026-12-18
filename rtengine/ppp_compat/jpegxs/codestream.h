// JPEG-XS (ISO/IEC 21122) / intoPIX TicoRAW codestream parser.
//
// Nikon "High Efficiency" and "High Efficiency *" NEF store the sensor frame
// (SubIFD1, Compression = 34713) as a JPEG-XS codestream signed by intoPIX
// ("CONTACT_INTOPIX_" in the CAP marker). This header declares a from-scratch
// parser covering only the profile Nikon emits: 4 components (Bayer RGGB split
// into 4 wavelet components), Nlx=5 horizontal + Nly=1 vertical decomposition
// levels, 14-bit samples, uniform (deadzone-free) quantisation.
//
// This is a NEWER JPEG-XS edition than SVT-JPEG-XS `main` (37-byte PIH with 13
// trailing edition bytes, 3-byte CDT records). The marker/field layout below is
// pinned empirically from the ten in-scope frames; SVT source is used only as
// an algorithm reference for the entropy/dequant/IDWT stages.
#ifndef POMRAW_JPEGXS_CODESTREAM_H
#define POMRAW_JPEGXS_CODESTREAM_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pomraw {
namespace jpegxs {

// One wavelet band inside a component (a single LL/HL/LH/HH subband at a given
// decomposition level). Dimensions are the coefficient extent for that band.
struct Band {
    int level = 0;           // decomposition level this band belongs to
    int orientation = 0;     // 0=LL 1=HL 2=LH 3=HH (per JPEG-XS band order)
    int width = 0;           // coefficient columns
    int height = 0;          // coefficient rows
    int gain = 0;            // WGT gain for this band
    int priority = 0;        // WGT refinement priority for this band
};

// One image component. Nikon splits the RGGB Bayer array into four components;
// three are wavelet-decomposed, one (CDT extra byte == 0) is not.
struct Component {
    int index = 0;
    int bitDepth = 0;        // Bc (14 for Nikon)
    int subsampleX = 1;      // Sx
    int subsampleY = 1;      // Sy
    int extra = 0;           // 3rd CDT byte (0x51 decomposed / 0x00 not)
    bool decomposed = false; // extra != 0
    int width = 0;           // component sample width  = Wf / max(Sx,1)
    int height = 0;          // component sample height = Hf / max(Sy,1)
    std::vector<Band> bands;
};

// Picture header (PIH) fields, plus the parsed CDT/WGT tables.
struct PictureHeader {
    std::uint32_t Lcod = 0;  // total codestream byte count
    int Ppih = 0, Plev = 0;
    int Wf = 0, Hf = 0;      // full frame width / height
    int Cw = 0;              // column width of a precinct (0 => single column)
    int Hsl = 0;             // slice height in precinct rows
    int Nc = 0;              // component count (4)
    int Ng = 0;              // coefficients per code group (4)
    int Ss = 0;              // code groups per significance group (8)
    int Bw = 0;              // wavelet bit budget (18)
    int Fq = 0, Br = 0;      // Fq nibble / Br nibble of byte 20
    int Fslc = 0, Ppoc = 0, Cpih = 0;   // byte 21 fields
    int Nlx = 0, Nly = 0;    // horizontal / vertical decomposition levels
    int Lh = 0, Rl = 0, Qpih = 0, Fs = 0, Rm = 0;  // coding-mode byte 23 fields
    std::vector<std::uint8_t> extra;    // 13 trailing edition-specific bytes
};

// The fully parsed codestream: headers, component geometry, and the byte offset
// where the first slice's entropy-coded data begins (just past SLH).
struct ParsedCodestream {
    PictureHeader pih;
    std::vector<Component> components;
    std::vector<std::uint8_t> cap;      // CAP payload (intoPIX signature)
    std::vector<std::uint8_t> nlt;      // NLT payload if present (else empty)
    // Raw WGT payload: (gain, priority) byte pairs in codestream band-scan
    // order. The entropy stage maps these onto the Pi geometry's canonical
    // bands via the global band-interleave order (see copy_weights_table).
    std::vector<std::uint8_t> wgt;
    std::size_t dataStart = 0;          // first entropy byte (after SLH)
    int firstSliceIndex = 0;
    // Precinct tiling derived from PIH.
    int precinctHeight = 0;             // 1 << Nly
    int precinctLineNum = 0;            // ceil(componentHeight / precinctHeight)
    int precinctColNum = 1;
    // Per-component sample grid. Nikon's TicoRAW-Bayer edition stores four
    // quarter-resolution CFA-quadrant planes, so each component is (Wf/2)x(Hf/2)
    // regardless of the CDT Sx/Sy=1 fields (pinned from PRO via lldb).
    int componentWidth = 0;             // Wf / 2
    int componentHeight = 0;            // Hf / 2
    int totalBands = 0;                 // sum over components (== WGT length)
    bool valid = false;
    std::string error;
};

// Locate the JPEG-XS strip inside a Nikon HE NEF (mirrors the detector in
// raw_decoder.cpp). Returns true and fills offset/count on success.
bool locate_codestream_strip(const std::string& nefPath,
                             std::uint64_t& stripOffset,
                             std::uint64_t& stripCount,
                             int& frameWidth,
                             int& frameHeight);

// Parse a codestream that begins at `data` (the SOC marker) and is `length`
// bytes long. Never throws; on failure returns a result with valid==false and
// a populated `error`.
ParsedCodestream parse_codestream(const std::uint8_t* data, std::size_t length);

}  // namespace jpegxs
}  // namespace pomraw

#endif  // POMRAW_JPEGXS_CODESTREAM_H
