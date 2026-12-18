// JPEG-XS entropy decode + inverse quantization. See entropy.h for scope and
// the faithful-port provenance (SVT Packing.c / EncDec.c / Dequant.c).
#include "entropy.h"

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cstdio>

#include "bitreader.h"

namespace pomraw {
namespace jpegxs {
namespace {

constexpr int kGroupSize = 4;              // GROUP_SIZE (Ng)
constexpr int kSignificanceGroupSize = 8;  // SIGNIFICANCE_GROUP_SIZE (Ss)
constexpr int kTruncationMax = 15;         // TRUNCATION_MAX
constexpr int kBitSign = 15;               // BITSTREAM_BIT_POSITION_SIGN
constexpr std::uint16_t kMaskSign = static_cast<std::uint16_t>(1u << 15);  // BITSTREAM_MASK_SIGN

constexpr std::uint8_t kCodeModeVerticalPred = 1;  // CODING_MODE_FLAG_VERTICAL_PRED
constexpr std::uint8_t kCodeModeSignificance = 2;  // CODING_MODE_FLAG_SIGNIFICANCE
constexpr std::uint8_t kCodeModeInvalid = 0xFF;    // CODING_MODE_FLAG_INVALID

inline std::uint32_t divRoundUp(std::uint32_t a, std::uint32_t b) { return (a + b - 1) / b; }

// EncDec.c compute_truncation.
std::uint8_t computeTruncation(std::uint8_t gain, std::uint8_t priority, std::uint8_t quantization,
                               std::uint8_t refinement) {
    std::uint8_t pumpUp = (priority < refinement) ? 1 : 0;
    if (quantization < gain + pumpUp) return 0;
    std::uint32_t trunc = quantization - gain - pumpUp;
    return static_cast<std::uint8_t>(trunc > kTruncationMax ? kTruncationMax : trunc);
}

// Per-(comp,band) full-height decode buffers.
struct BandState {
    std::uint32_t width = 0, height = 0;      // coefficient extent (full band)
    std::uint32_t heightLines = 0;            // lines per precinct
    std::uint32_t gcliWidth = 0, sigWidth = 0;
    std::vector<std::uint16_t> coeff;         // width*height (magnitude+sign, then signed bits)
    std::vector<std::uint8_t> gcli;           // gcliWidth*height
    std::vector<std::uint8_t> sig;            // sigWidth*height
    std::vector<std::uint8_t> leftoverSigns;  // per absolute row
    std::uint8_t gain = 0, priority = 0;
    std::uint8_t gtli = 0;                    // current precinct's truncation
    std::uint8_t gtliPrev = 0;                // previous precinct's truncation
};

// PACKING_APPEND_PLACEHOLDER

// One VLC symbol (unary leading-run), decrementing the precinct bit budget.
// Returns the decoded value; sets `err` and returns 0 on an invalid code
// (no terminator within 32 bits) — mirrors SVT's `error |= x` / (x<0) path.
inline int vlcNext(BitReader& br, std::int32_t& bitsLeft, bool& err) {
    const std::uint64_t budget = bitsLeft > 0 ? static_cast<std::uint64_t>(bitsLeft) : 0;
    const int v = readVlcLeadingRun(br, budget);
    if (v < 0) { err = true; return 0; }
    bitsLeft -= (v + 1);
    return v;
}

// Packing.c unpack_raw_gclis: gcli_width nibbles, aligned 4-bit reads.
void unpackRawGclis(BitReader& br, std::uint8_t* gclis, std::uint32_t w) {
    for (std::uint32_t i = 0; i < w; ++i) gclis[i] = br.read4Align4();
}

// Packing.c unpack_gclis_significance: 1 bit per significance group (1 => the
// group is INsignificant).
void unpackSignificance(BitReader& br, BandState& bs, std::uint32_t absRow) {
    std::uint8_t* data = bs.sig.data() + absRow * bs.sigWidth;
    for (std::uint32_t i = 0; i < bs.sigWidth; ++i) data[i] = br.read1();
}

// Packing.c unpack_pred_zero_gclis_no_significance.
bool unpackPredZeroNoSig(BitReader& br, BandState& bs, std::uint32_t absRow, std::int32_t& bitsLeft) {
    std::uint8_t* gclis = bs.gcli.data() + absRow * bs.gcliWidth;
    const std::uint8_t gtli = bs.gtli;
    bool err = false;
    for (std::uint32_t i = 0; i < bs.gcliWidth; ++i)
        gclis[i] = static_cast<std::uint8_t>(gtli + vlcNext(br, bitsLeft, err));
    return !err;
}

// Packing.c unpack_pred_zero_gclis_significance.
bool unpackPredZeroSig(BitReader& br, BandState& bs, std::uint32_t absRow, std::int32_t& bitsLeft) {
    std::uint8_t* gclis = bs.gcli.data() + absRow * bs.gcliWidth;
    const std::uint8_t* sigs = bs.sig.data() + absRow * bs.sigWidth;
    const std::uint8_t gtli = bs.gtli;
    const std::uint32_t groupNum = bs.gcliWidth / kSignificanceGroupSize;
    const std::uint32_t leftover = bs.gcliWidth % kSignificanceGroupSize;
    bool err = false;
    for (std::uint32_t g = 0; g < groupNum; ++g) {
        if (!sigs[g]) {  // significant
            for (int i = 0; i < kSignificanceGroupSize; ++i)
                gclis[g * kSignificanceGroupSize + i] =
                    static_cast<std::uint8_t>(gtli + vlcNext(br, bitsLeft, err));
        } else {
            std::memset(gclis + g * kSignificanceGroupSize, gtli, kSignificanceGroupSize);
        }
    }
    if (leftover) {
        const std::uint32_t base = groupNum * kSignificanceGroupSize;
        if (!sigs[groupNum]) {
            for (std::uint32_t i = 0; i < leftover; ++i)
                gclis[base + i] = static_cast<std::uint8_t>(gtli + vlcNext(br, bitsLeft, err));
        } else {
            std::memset(gclis + base, gtli, leftover);
        }
    }
    return !err;
}

// Vertical-prediction delta mapping shared by the two vertical-pred unpackers.
inline std::int8_t vpDelta(int x, int mTop, int gtli) {
    const int threshold = std::max(mTop - gtli, 0);
    if (x > 2 * threshold) return static_cast<std::int8_t>(x - threshold);
    if (x > 0) return (x & 1) ? static_cast<std::int8_t>(-((x + 1) / 2))
                              : static_cast<std::int8_t>(x / 2);
    return 0;
}

// Packing.c unpack_verical_pred_gclis_no_significance. `topRow` is the absolute
// coefficient row used as the vertical predictor (absRow-1 in this layout).
bool unpackVertPredNoSig(BitReader& br, BandState& bs, std::uint32_t absRow, std::uint32_t topRow,
                         std::uint8_t gtliTop, std::int32_t& bitsLeft) {
    const std::uint8_t gtli = bs.gtli;
    const std::int8_t t = std::max<std::int8_t>(static_cast<std::int8_t>(gtliTop), static_cast<std::int8_t>(gtli));
    std::uint8_t* gclis = bs.gcli.data() + absRow * bs.gcliWidth;
    const std::uint8_t* gclisTop = bs.gcli.data() + topRow * bs.gcliWidth;
    bool err = false;
    for (std::uint32_t i = 0; i < bs.gcliWidth; ++i) {
        const int mTop = std::max<int>(gclisTop[i], t);
        const int x = vlcNext(br, bitsLeft, err);
        gclis[i] = static_cast<std::uint8_t>(mTop + vpDelta(x, mTop, gtli));
    }
    return !err;
}

// Packing.c unpack_verical_pred_gclis_significance.
bool unpackVertPredSig(BitReader& br, BandState& bs, std::uint32_t absRow, std::uint32_t topRow,
                       std::uint8_t gtliTop, int runMode, std::int32_t& bitsLeft) {
    const std::uint8_t gtli = bs.gtli;
    const std::int8_t t = std::max<std::int8_t>(static_cast<std::int8_t>(gtliTop), static_cast<std::int8_t>(gtli));
    std::uint8_t* gclis = bs.gcli.data() + absRow * bs.gcliWidth;
    const std::uint8_t* gclisTop = bs.gcli.data() + topRow * bs.gcliWidth;
    const std::uint8_t* sigs = bs.sig.data() + absRow * bs.sigWidth;
    const std::uint32_t groupNum = bs.gcliWidth / kSignificanceGroupSize;
    const std::uint32_t leftover = bs.gcliWidth % kSignificanceGroupSize;
    bool err = false;
    auto doGroup = [&](std::uint32_t base, std::uint32_t count, bool significant) {
        if (significant) {
            for (std::uint32_t i = 0; i < count; ++i) {
                const int mTop = std::max<int>(gclisTop[base + i], t);
                const int x = vlcNext(br, bitsLeft, err);
                gclis[base + i] = static_cast<std::uint8_t>(mTop + vpDelta(x, mTop, gtli));
            }
        } else if (runMode) {
            std::memset(gclis + base, gtli, count);
        } else {
            for (std::uint32_t i = 0; i < count; ++i)
                gclis[base + i] = static_cast<std::uint8_t>(std::max<int>(gclisTop[base + i], t));
        }
    };
    for (std::uint32_t g = 0; g < groupNum; ++g)
        doGroup(g * kSignificanceGroupSize, kSignificanceGroupSize, !sigs[g]);
    if (leftover) doGroup(groupNum * kSignificanceGroupSize, leftover, !sigs[groupNum]);
    return !err;
}

// Packing.c unpack_data_single_group: bit-plane transpose across GROUP_SIZE.
void unpackDataSingleGroup(BitReader& br, std::uint16_t* buf, std::int32_t size, std::int8_t gtli) {
    std::uint32_t tmp[4] = {0, 0, 0, 0};
    const std::int32_t readPlanes = (size > kTruncationMax) ? kTruncationMax : size;
    for (std::int32_t bits = 0; bits < readPlanes - 1; ++bits) {
        const std::uint8_t val = br.read4Align4();
        tmp[3] = (tmp[3] | (val & 1)) << 1;
        tmp[2] = (tmp[2] | (val & 2)) << 1;
        tmp[1] = (tmp[1] | (val & 4)) << 1;
        tmp[0] = (tmp[0] | (val & 8)) << 1;
    }
    const std::uint8_t val = br.read4Align4();
    buf[3] = static_cast<std::uint16_t>(((tmp[3] | (val & 1)) >> 0) << gtli);
    buf[2] = static_cast<std::uint16_t>(((tmp[2] | (val & 2)) >> 1) << gtli);
    buf[1] = static_cast<std::uint16_t>(((tmp[1] | (val & 4)) >> 2) << gtli);
    buf[0] = static_cast<std::uint16_t>(((tmp[0] | (val & 8)) >> 3) << gtli);
}

// Packing.c unpack_data_c. sign_flag = hdr_Fs (1 for Nikon => signs are in the
// separate sign sub-packet, so this only reads magnitudes here).
bool unpackData(BitReader& br, std::uint16_t* buf, std::uint32_t w, const std::uint8_t* gclis,
                std::uint8_t gtli, std::uint8_t signFlag, std::uint8_t* leftoverSignsNum,
                std::int32_t& bitsLeft) {
    const std::uint32_t groupNum = w / kGroupSize;
    const std::uint32_t leftover = w % kGroupSize;
    auto readSignsInline = [&](std::uint16_t* dst, std::uint8_t val) {
        dst[3] |= static_cast<std::uint16_t>((unsigned)val << kBitSign);
        dst[2] |= static_cast<std::uint16_t>((unsigned)(val & 2) << (kBitSign - 1));
        dst[1] |= static_cast<std::uint16_t>((unsigned)(val & 4) << (kBitSign - 2));
        dst[0] |= static_cast<std::uint16_t>((unsigned)(val & 8) << (kBitSign - 3));
    };
    for (std::uint32_t g = 0; g < groupNum; ++g) {
        std::memset(buf, 0, sizeof(std::uint16_t) * kGroupSize);
        const std::int32_t planes = static_cast<std::int32_t>(gclis[g]) - gtli;
        if (planes > 0) {
            bitsLeft -= 4 * (planes + (signFlag ? 0 : 1));
            if (bitsLeft < 0) return false;
            std::uint16_t s[4] = {0, 0, 0, 0};
            if (!signFlag) { const std::uint8_t v = br.read4Align4(); readSignsInline(s, v); }
            unpackDataSingleGroup(br, buf, planes, static_cast<std::int8_t>(gtli));
            if (!signFlag) { buf[0] |= s[0]; buf[1] |= s[1]; buf[2] |= s[2]; buf[3] |= s[3]; }
        }
        buf += kGroupSize;
    }
    if (leftover) {
        std::uint16_t tmp[kGroupSize] = {0, 0, 0, 0};
        const std::int32_t planes = static_cast<std::int32_t>(gclis[groupNum]) - gtli;
        if (planes > 0) {
            bitsLeft -= 4 * (planes + (signFlag ? 0 : 1));
            if (bitsLeft < 0) return false;
            std::uint16_t s[4] = {0, 0, 0, 0};
            if (!signFlag) { const std::uint8_t v = br.read4Align4(); readSignsInline(s, v); }
            unpackDataSingleGroup(br, tmp, planes, static_cast<std::int8_t>(gtli));
            if (!signFlag) { tmp[0] |= s[0]; tmp[1] |= s[1]; tmp[2] |= s[2]; tmp[3] |= s[3]; }
        }
        if (signFlag) {
            std::uint8_t n = 0;
            for (std::uint32_t i = leftover; i < kGroupSize; ++i) n += tmp[i] ? 1 : 0;
            *leftoverSignsNum = n;
        }
        std::memcpy(buf, tmp, sizeof(std::uint16_t) * leftover);
    } else if (signFlag) {
        *leftoverSignsNum = 0;
    }
    return true;
}

// Packing.c unpack_sign: one bit per nonzero coefficient, then skip the
// leftover-group sign bits.
bool unpackSign(BitReader& br, std::uint16_t* buf, std::uint32_t w, std::uint8_t leftoverSignsNum,
                std::int32_t& bitsLeft) {
    for (std::uint32_t i = 0; i < w; ++i) {
        if (buf[i] != 0) {
            --bitsLeft;
            if (bitsLeft < 0) return false;
            const std::uint16_t sign = br.read1();
            buf[i] |= static_cast<std::uint16_t>(sign << kBitSign);
        }
    }
    if (leftoverSignsNum && (w % kGroupSize)) {
        bitsLeft -= leftoverSignsNum;
        if (bitsLeft < 0) return false;
        br.skipBits(leftoverSignsNum);
    }
    return true;
}

// PRECINCT_APPEND_PLACEHOLDER

struct PacketHeader {
    std::uint8_t rawMode = 0;
    std::uint32_t dataLen = 0;
    std::uint32_t gcliLen = 0;
    std::uint32_t signLen = 0;
};

// ParseHeader.c get_packet_header. Requires the reader to be byte-aligned.
PacketHeader getPacketHeader(BitReader& br, bool longHdr) {
    PacketHeader h;
    std::uint8_t m[7] = {0, 0, 0, 0, 0, 0, 0};
    const int n = longHdr ? 7 : 5;
    for (int i = 0; i < n; ++i) m[i] = br.read8();
    h.rawMode = m[0] >> 7;
    if (longHdr) {
        h.dataLen = ((static_cast<std::uint32_t>(m[0]) & 0x7F) << 13) |
                    (static_cast<std::uint32_t>(m[1]) << 5) | ((static_cast<std::uint32_t>(m[2]) >> 3) & 0x1F);
        h.gcliLen = ((static_cast<std::uint32_t>(m[2]) & 0x07) << 17) | (static_cast<std::uint32_t>(m[3]) << 9) |
                    (static_cast<std::uint32_t>(m[4]) << 1) | (static_cast<std::uint32_t>(m[5]) >> 7);
        h.signLen = ((static_cast<std::uint32_t>(m[5]) & 0x7F) << 8) | m[6];
    } else {
        h.dataLen = ((static_cast<std::uint32_t>(m[0]) & 0x7F) << 8) | static_cast<std::uint32_t>(m[1]);
        h.gcliLen = ((((static_cast<std::uint32_t>(m[2]) << 3) >> 2) << 4)) | (m[3] >> 3);
        h.signLen = ((static_cast<std::uint32_t>(m[3]) & 0x07) << 8) | m[4];
    }
    return h;
}

// Dequant.c inv_quant_deadzone (Qpih == QUANT_TYPE_DEADZONE == 0).
void invQuantDeadzone(std::uint16_t* buf, std::uint32_t size, const std::uint8_t* gclis, std::uint8_t gtli) {
    if (gtli == 0) return;
    for (std::uint32_t i = 0; i < size; ++i) {
        const std::int8_t gcli = static_cast<std::int8_t>(gclis[i / kGroupSize]);
        if ((gcli > gtli) && (buf[i] & ~kMaskSign)) buf[i] |= static_cast<std::uint16_t>(1u << (gtli - 1));
    }
}

// Dequant.c inv_quant_uniform (Qpih == QUANT_TYPE_UNIFORM == 1).
void invQuantUniform(std::uint16_t* buf, std::uint32_t size, const std::uint8_t* gclis, std::uint8_t gtli) {
    if (gtli == 0) return;
    for (std::uint32_t i = 0; i < size; ++i) {
        const std::int8_t gcli = static_cast<std::int8_t>(gclis[i / kGroupSize]);
        if ((gcli > gtli) && (buf[i] & ~kMaskSign)) {
            const std::uint16_t sign = buf[i] & kMaskSign;
            std::uint16_t val = buf[i] & ~kMaskSign;
            const std::uint8_t scale = static_cast<std::uint8_t>(gcli - gtli + 1);
            std::uint32_t acc = 0;
            for (; val > 0; val = static_cast<std::uint16_t>(val >> scale)) acc += val;
            buf[i] = static_cast<std::uint16_t>(acc) | sign;
        }
    }
}

// Precinct.c inv_sign_c: sign-magnitude (sign in bit 15) -> two's complement.
void invSign(std::uint16_t* buf, std::uint32_t size) {
    for (std::uint32_t i = 0; i < size; ++i) {
        const std::uint16_t val = buf[i];
        buf[i] = (val & kMaskSign) ? static_cast<std::uint16_t>(-static_cast<int>(val & ~kMaskSign)) : val;
    }
}

// Decode one precinct-line (single-column). Mirrors Packing.c unpack_precinct
// plus inv_precinct_calculate_data. `firstInSlice` => prec_top is NULL (no
// vertical prediction allowed). Returns false on a fatal bitstream error.
bool unpackPrecinct(BitReader& br, const Pi& pi, std::vector<std::vector<BandState>>& state,
                    std::uint32_t precinctLine, bool firstInSlice, bool longHdr, std::uint8_t fs,
                    std::uint8_t runMode, std::uint8_t qpih, EntropyResult& out) {
    const int ptype = (precinctLine == pi.precinctsLineNum - 1) ? PRECINCT_LAST_NORMAL : PRECINCT_NORMAL;

    // --- Precinct header ---
    const std::uint32_t precinctLenBytes = br.read24();
    const std::uint8_t quantization = br.read8();
    const std::uint8_t refinement = br.read8();

    std::vector<std::uint8_t> codingModes(pi.bandsNumAll, kCodeModeInvalid);
    for (std::uint32_t band = 0; band < pi.bandsNumAll; ++band) {
        if (pi.globalBandInfo[band].bandId == kBandNotExist) continue;
        codingModes[band] = br.read2();
    }
    br.alignToByte();
    // Nikon's TicoRAW encoder sets CODING_MODE_FLAG_VERTICAL_PRED on every band
    // uniformly, including the first precinct-line of each slice where no top
    // row exists. SVT rejects that; the intoPIX/PRO reference decoder instead
    // decodes those rows as pred-from-zero. Vertical prediction against an
    // all-zero top with gtli_top==gtli degenerates EXACTLY to pred-from-zero
    // (m_top=gtli, threshold=0 => gcli=gtli+x; insignificant groups => gtli),
    // so masking the flag on the top-less row (ypos==0 of a slice's first line)
    // is bit-identical to what the encoder assumed. See unpackPrecinct GCLI.

    std::int32_t bitsLeft = static_cast<std::int32_t>(precinctLenBytes) * 8;
    const std::uint32_t bytePosPrecinct = br.usedBytes();

    // Truncation position per band (compute_truncation) + remember previous.
    for (std::uint32_t c = 0; c < pi.compsNum; ++c)
        for (std::uint32_t b = 0; b < pi.components[c].bandsNum; ++b) {
            BandState& bs = state[c][b];
            bs.gtliPrev = bs.gtli;
            bs.gtli = computeTruncation(bs.gain, bs.priority, quantization, refinement);
        }

    // PACKET_LOOP_PLACEHOLDER
    for (std::uint32_t p = 0; p < pi.packetsNum; ++p) {
        const PiPacket& pk = pi.packets[p];
        const std::uint32_t ypos = pk.lineIdx;

        // --- Packet header (present only if at least one band is included) ---
        bool skip = true;
        PacketHeader pkt;
        for (std::uint32_t bandIdx : pk.bandList) {
            const std::uint32_t b = pi.globalBandInfo[bandIdx].bandId;
            const std::uint32_t c = pi.globalBandInfo[bandIdx].compId;
            if (ypos < pi.pInfo[ptype][c][b].height) {
                const std::int32_t hdrBits = (longHdr ? 7 : 5) * 8;
                bitsLeft -= hdrBits;
                if (bitsLeft < 0) { out.error = "packet header budget"; return false; }
                pkt = getPacketHeader(br, longHdr);
                skip = false;
                break;
            }
        }
        if (skip) continue;

        if (static_cast<std::uint32_t>(bitsLeft) < (pkt.dataLen + pkt.gcliLen + pkt.signLen) * 8) {
            out.error = "packet sub-length budget";
            return false;
        }

        std::uint32_t lenBefore = 0;
        if (pkt.rawMode) {
            lenBefore = br.usedBytes();
            for (std::uint32_t bandIdx : pk.bandList) {
                const std::uint32_t b = pi.globalBandInfo[bandIdx].bandId;
                const std::uint32_t c = pi.globalBandInfo[bandIdx].compId;
                const auto& bi = pi.pInfo[ptype][c][b];
                if (ypos >= bi.height) continue;
                const std::uint32_t absRow = precinctLine * state[c][b].heightLines + ypos;
                bitsLeft -= bi.gcliWidth * 4;
                if (bitsLeft < 0) { out.error = "raw gcli budget"; return false; }
                unpackRawGclis(br, state[c][b].gcli.data() + absRow * state[c][b].gcliWidth, bi.gcliWidth);
            }
        } else {
            // Significance sub-packet (optional per band).
            for (std::uint32_t bandIdx : pk.bandList) {
                const std::uint32_t b = pi.globalBandInfo[bandIdx].bandId;
                const std::uint32_t c = pi.globalBandInfo[bandIdx].compId;
                const auto& bi = pi.pInfo[ptype][c][b];
                if (ypos >= bi.height) continue;
                if (codingModes[bandIdx] & kCodeModeSignificance) {
                    bitsLeft -= bi.significanceWidth;
                    if (bitsLeft < 0) { out.error = "significance budget"; return false; }
                    const std::uint32_t absRow = precinctLine * state[c][b].heightLines + ypos;
                    unpackSignificance(br, state[c][b], absRow);
                }
            }
            br.alignToByte();
            bitsLeft -= bitsLeft & 7;
            lenBefore = br.usedBytes();

            // GCLI sub-packet (VLC).
            for (std::uint32_t bandIdx : pk.bandList) {
                const std::uint32_t b = pi.globalBandInfo[bandIdx].bandId;
                const std::uint32_t c = pi.globalBandInfo[bandIdx].compId;
                const auto& bi = pi.pInfo[ptype][c][b];
                if (ypos >= bi.height) continue;
                BandState& bs = state[c][b];
                const std::uint32_t absRow = precinctLine * bs.heightLines + ypos;
                const std::uint32_t topRow = absRow - 1;
                const std::uint8_t gtliTop = (ypos == 0) ? bs.gtliPrev : bs.gtli;
                // No top row exists for the first line of a slice's first
                // precinct-line: decode those rows as pred-from-zero (see the
                // precinct-header note on Nikon's uniform vertical-pred flag).
                const bool topAvailable = !(firstInSlice && ypos == 0);
                const bool useVertPred = (codingModes[bandIdx] & kCodeModeVerticalPred) && topAvailable;
                bool ok = true;
                if (codingModes[bandIdx] & kCodeModeSignificance) {
                    if (useVertPred)
                        ok = unpackVertPredSig(br, bs, absRow, topRow, gtliTop, runMode, bitsLeft);
                    else
                        ok = unpackPredZeroSig(br, bs, absRow, bitsLeft);
                } else {
                    if (useVertPred)
                        ok = unpackVertPredNoSig(br, bs, absRow, topRow, gtliTop, bitsLeft);
                    else
                        ok = unpackPredZeroNoSig(br, bs, absRow, bitsLeft);
                }
                if (!ok) { out.error = "invalid VLC in GCLI sub-packet"; return false; }
            }
        }
        br.alignToByte();
        bitsLeft -= bitsLeft & 7;

        std::uint32_t subLen = br.usedBytes() - lenBefore;
        if (subLen != pkt.gcliLen) {
            // Framing resync: the packet header declares each sub-packet's byte
            // length precisely so the decoder can navigate independently of the
            // per-coefficient decode. Seek to the declared boundary (whether we
            // under- or over-ran) and rebuild the precinct bit budget from the
            // byte-aligned position. This keeps packet framing locked even when
            // an individual sub-packet's coefficient decode diverges.
            const std::uint32_t target = lenBefore + pkt.gcliLen;
            br.seekByte(target);
            bitsLeft = static_cast<std::int32_t>(precinctLenBytes) * 8 -
                       static_cast<std::int32_t>(target - bytePosPrecinct) * 8;
            ++out.oracleMismatches;
        }

        // Data sub-packet.
        lenBefore = br.usedBytes();
        for (std::uint32_t bandIdx : pk.bandList) {
            const std::uint32_t b = pi.globalBandInfo[bandIdx].bandId;
            const std::uint32_t c = pi.globalBandInfo[bandIdx].compId;
            const auto& bi = pi.pInfo[ptype][c][b];
            if (ypos >= bi.height) continue;
            BandState& bs = state[c][b];
            const std::uint32_t absRow = precinctLine * bs.heightLines + ypos;
            if (!unpackData(br, bs.coeff.data() + absRow * bs.width, bi.width,
                            bs.gcli.data() + absRow * bs.gcliWidth, bs.gtli, fs,
                            &bs.leftoverSigns[absRow], bitsLeft)) {
                out.error = "unpack_data invalid bitstream";
                return false;
            }
        }
        br.alignToByte();
        bitsLeft -= bitsLeft & 7;

        subLen = br.usedBytes() - lenBefore;
        if (subLen != pkt.dataLen) {
            const std::uint32_t target = lenBefore + pkt.dataLen;
            br.seekByte(target);
            bitsLeft = static_cast<std::int32_t>(precinctLenBytes) * 8 -
                       static_cast<std::int32_t>(target - bytePosPrecinct) * 8;
            ++out.oracleMismatches;
        }

        // Sign sub-packet (Fs == 1).
        if (fs) {
            lenBefore = br.usedBytes();
            for (std::uint32_t bandIdx : pk.bandList) {
                const std::uint32_t b = pi.globalBandInfo[bandIdx].bandId;
                const std::uint32_t c = pi.globalBandInfo[bandIdx].compId;
                const auto& bi = pi.pInfo[ptype][c][b];
                if (ypos >= bi.height) continue;
                BandState& bs = state[c][b];
                const std::uint32_t absRow = precinctLine * bs.heightLines + ypos;
                if (!unpackSign(br, bs.coeff.data() + absRow * bs.width, bi.width,
                                bs.leftoverSigns[absRow], bitsLeft)) {
                    out.error = "unpack_sign invalid bitstream";
                    return false;
                }
            }
            br.alignToByte();
            bitsLeft -= bitsLeft & 7;

            subLen = br.usedBytes() - lenBefore;
            if (subLen != pkt.signLen) {
                const std::uint32_t target = lenBefore + pkt.signLen;
                br.seekByte(target);
                bitsLeft = static_cast<std::int32_t>(precinctLenBytes) * 8 -
                           static_cast<std::int32_t>(target - bytePosPrecinct) * 8;
                ++out.oracleMismatches;
            }
        }
    }

    // --- Precinct padding check (oracle) ---
    const std::int32_t consumed = static_cast<std::int32_t>(br.usedBytes()) - static_cast<std::int32_t>(bytePosPrecinct);
    const std::int32_t padding = static_cast<std::int32_t>(precinctLenBytes) - consumed;
    if (padding < 0) {
        out.error = "precinct overrun";
        return false;
    }
    br.addPadding(static_cast<std::uint32_t>(padding));

    // --- Dequant + inv_sign for this precinct's rows ---
    for (std::uint32_t c = 0; c < pi.compsNum; ++c)
        for (std::uint32_t b = 0; b < pi.components[c].bandsNum; ++b) {
            BandState& bs = state[c][b];
            const auto& bi = pi.pInfo[ptype][c][b];
            const std::uint32_t absRowStart = precinctLine * bs.heightLines;
            for (std::uint32_t y = 0; y < bi.height; ++y) {
                const std::uint32_t absRow = absRowStart + y;
                if (absRow >= bs.height) break;
                std::uint16_t* coeff = bs.coeff.data() + absRow * bs.width;
                const std::uint8_t* gclis = bs.gcli.data() + absRow * bs.gcliWidth;
                if (qpih == 0) invQuantDeadzone(coeff, bi.width, gclis, bs.gtli);
                else invQuantUniform(coeff, bi.width, gclis, bs.gtli);
                invSign(coeff, bi.width);
            }
        }
    return true;
}

// DRIVER_APPEND_PLACEHOLDER
}  // namespace

EntropyResult decodeEntropy(const Pi& pi, const ParsedCodestream& cs, const std::uint8_t* data,
                            std::size_t length) {
    EntropyResult out;
    if (!data || cs.dataStart < 6 || cs.dataStart > length) {
        out.error = "bad data pointer / dataStart";
        return out;
    }

    // Allocate per-(comp,band) full-height decode buffers.
    std::vector<std::vector<BandState>> state(pi.compsNum);
    for (std::uint32_t c = 0; c < pi.compsNum; ++c) {
        state[c].resize(pi.components[c].bandsNum);
        for (std::uint32_t b = 0; b < pi.components[c].bandsNum; ++b) {
            BandState& bs = state[c][b];
            bs.width = pi.components[c].bands[b].width;
            bs.height = pi.components[c].bands[b].height;
            bs.heightLines = pi.components[c].bands[b].heightLinesNum;
            bs.gcliWidth = divRoundUp(bs.width, pi.coeffGroupSize);
            bs.sigWidth = divRoundUp(bs.gcliWidth, pi.significanceGroupSize);
            bs.coeff.assign(static_cast<std::size_t>(bs.width) * bs.height, 0);
            bs.gcli.assign(static_cast<std::size_t>(bs.gcliWidth) * bs.height, 0);
            bs.sig.assign(static_cast<std::size_t>(bs.sigWidth) * bs.height, 0);
            bs.leftoverSigns.assign(bs.height, 0);
        }
    }

    // Map the WGT (gain, priority) table onto the canonical Pi bands.
    //
    // The intoPIX TicoRAW edition stores WGT GROUP-MAJOR, not in SVT-JPEG-XS's
    // global-band-interleave order (SVT copy_weights_table would mis-assign every
    // gain here). Layout: the LP block first — every component in CODESTREAM
    // order, each contributing its LP-group bands [0..decomH]; the flat
    // (non-decomposed) component contributes its single band inline at its own
    // codestream position — then the HP block: each decomposed component (again
    // codestream order) contributing its HP-group bands [decomH+1 .. bandsNum-1].
    // For Nikon's cs order [cs0,cs1,cs2=flat,cs3] this yields the 19-entry LP
    // block (cs0.b0-5, cs1.b0-5, flat.b0, cs3.b0-5) then the 6-entry HP block
    // (cs0.b6-7, cs1.b6-7, cs3.b6-7) = 25 bands. Verified byte-exact: all packets
    // consume exactly the declared GCLI+DATA+SIGN lengths across every precinct.
    {
        const std::uint32_t lpLast = pi.decomH;  // inclusive last LP band index
        std::uint32_t idx = 0;
        auto assign = [&](std::uint32_t c, std::uint32_t b) {
            if ((idx * 2 + 1) < cs.wgt.size()) {
                state[c][b].gain = cs.wgt[idx * 2];
                state[c][b].priority = cs.wgt[idx * 2 + 1];
            }
            ++idx;
        };
        // Map codestream index -> canonical slot.
        std::vector<int> byCs(pi.compsNum, -1);
        for (std::uint32_t c = 0; c < pi.compsNum; ++c)
            if (pi.components[c].origIndex >= 0 &&
                static_cast<std::uint32_t>(pi.components[c].origIndex) < pi.compsNum)
                byCs[pi.components[c].origIndex] = static_cast<int>(c);
        // LP block, codestream order (flat contributes its single band once).
        for (std::uint32_t csi = 0; csi < pi.compsNum; ++csi) {
            const int c = byCs[csi];
            if (c < 0) continue;
            const std::uint32_t cu = static_cast<std::uint32_t>(c);
            if (pi.components[cu].bandsNum > 1)
                for (std::uint32_t b = 0; b <= lpLast; ++b) assign(cu, b);
            else
                assign(cu, 0);
        }
        // HP block, decomposed components in codestream order.
        for (std::uint32_t csi = 0; csi < pi.compsNum; ++csi) {
            const int c = byCs[csi];
            if (c < 0) continue;
            const std::uint32_t cu = static_cast<std::uint32_t>(c);
            if (pi.components[cu].bandsNum > 1)
                for (std::uint32_t b = lpLast + 1; b < pi.components[cu].bandsNum; ++b)
                    assign(cu, b);
        }
    }

    const bool longHdr = cs.pih.Lh || !pi.useShortHeader;
    const std::uint8_t fs = static_cast<std::uint8_t>(cs.pih.Fs);
    const std::uint8_t runMode = static_cast<std::uint8_t>(cs.pih.Rm);
    const std::uint8_t qpih = static_cast<std::uint8_t>(cs.pih.Qpih);

    // Start at the first SLH (dataStart points just past it).
    BitReader br(data, length);
    br.seekByte(cs.dataStart - 6);

    std::uint32_t precinctLine = 0;
    for (std::uint32_t s = 0; s < pi.sliceNum; ++s) {
        // Slice header: SLH marker (0xFF20), size (==4), slice index.
        if (!br.enoughBytes(6)) { out.error = "truncated slice header"; return out; }
        const std::uint16_t marker = br.read16();
        const std::uint16_t size = br.read16();
        const std::uint16_t sliceIdx = br.read16();
        (void)sliceIdx;
        if (marker != 0xFF20 || size != 4) {
            out.error = "bad slice header at slice " + std::to_string(s);
            return out;
        }

        const std::uint32_t linesThisSlice =
            std::min(pi.precinctsPerSlice, pi.precinctsLineNum - s * pi.precinctsPerSlice);
        for (std::uint32_t pl = 0; pl < linesThisSlice; ++pl, ++precinctLine) {
            const bool firstInSlice = (pl == 0);
            if (!unpackPrecinct(br, pi, state, precinctLine, firstInSlice, longHdr, fs, runMode, qpih, out))
                return out;
            ++out.precinctsDecoded;
        }
    }

    // Emit signed band planes.
    out.coeff.resize(pi.compsNum);
    for (std::uint32_t c = 0; c < pi.compsNum; ++c) {
        out.coeff[c].resize(pi.components[c].bandsNum);
        for (std::uint32_t b = 0; b < pi.components[c].bandsNum; ++b) {
            BandState& bs = state[c][b];
            BandCoeffs& bc = out.coeff[c][b];
            bc.width = bs.width;
            bc.height = bs.height;
            bc.coeff.resize(bs.coeff.size());
            for (std::size_t i = 0; i < bs.coeff.size(); ++i)
                bc.coeff[i] = static_cast<std::int16_t>(bs.coeff[i]);
        }
    }
    out.ok = true;
    return out;
}

}  // namespace jpegxs
}  // namespace pomraw


