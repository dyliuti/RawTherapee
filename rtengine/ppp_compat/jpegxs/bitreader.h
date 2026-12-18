// MSB-first bit reader for the JPEG-XS entropy stage.
//
// A JPEG-XS bitstream is consumed most-significant-bit-first within each byte.
// This mirrors SVT-JPEG-XS's bitstream_reader_t semantics (bits_used counts
// from the MSB of the current byte) but exposes a cleaner C++ surface. It is
// header-only so the entropy unit tests can exercise it without extra linkage.
#ifndef POMRAW_JPEGXS_BITREADER_H
#define POMRAW_JPEGXS_BITREADER_H

#include <cstddef>
#include <cstdint>

namespace pomraw {
namespace jpegxs {

class BitReader {
public:
    BitReader(const std::uint8_t* mem, std::size_t size)
        : mem_(mem), size_(size), offset_(0), bitsUsed_(0) {}

    // Bits remaining from the current position to end of buffer.
    std::uint64_t leftBits() const {
        return (static_cast<std::uint64_t>(size_) - offset_) * 8 - bitsUsed_;
    }
    bool enoughBits(std::uint32_t n) const { return n <= leftBits(); }
    bool enoughBytes(std::uint32_t n) const {
        return n <= (size_ - offset_ - (bitsUsed_ ? 1 : 0));
    }

    // Byte offset consumed so far (a partially-used byte does not count as
    // consumed, matching bitstream_reader_get_used_bytes).
    std::uint32_t usedBytes() const { return static_cast<std::uint32_t>(offset_); }

    // Read a single bit, MSB-first. Returns 0 past end of buffer (defensive;
    // callers gate on enoughBits for correctness).
    std::uint8_t readBit() {
        if (offset_ >= size_) return 0;
        const std::uint8_t val = (mem_[offset_] >> (7 - bitsUsed_)) & 0x1;
        if (++bitsUsed_ == 8) { bitsUsed_ = 0; ++offset_; }
        return val;
    }

    // Read up to 32 bits MSB-first, returned right-aligned.
    std::uint32_t readBits(unsigned n) {
        std::uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i) v = (v << 1) | readBit();
        return v;
    }

    std::uint8_t read1() { return readBit(); }
    std::uint8_t read2() { return static_cast<std::uint8_t>(readBits(2)); }
    std::uint8_t read4() { return static_cast<std::uint8_t>(readBits(4)); }
    std::uint8_t read8() { return static_cast<std::uint8_t>(readBits(8)); }
    std::uint16_t read16() { return static_cast<std::uint16_t>(readBits(16)); }
    std::uint32_t read24() { return readBits(24); }
    std::uint32_t read32() { return readBits(32); }

    // Read a 4-bit nibble when the stream is known to be aligned to a 0- or
    // 4-bit boundary (GCLI raw mode). Faster path used by unpack_raw_gclis.
    std::uint8_t read4Align4() {
        if (offset_ >= size_) return 0;
        std::uint8_t val;
        if (bitsUsed_ == 4) {
            val = mem_[offset_] & 0xF;
            bitsUsed_ = 0;
            ++offset_;
        } else {  // bitsUsed_ == 0
            val = mem_[offset_] >> 4;
            bitsUsed_ = 4;
        }
        return val;
    }

    void alignToByte() {
        if (bitsUsed_) { bitsUsed_ = 0; ++offset_; }
    }

    void skipBits(std::uint32_t n) {
        const std::uint32_t total = bitsUsed_ + n;
        offset_ += total / 8;
        bitsUsed_ = total % 8;
    }

    // Advance by whole bytes (packet padding). Must be byte-aligned.
    void addPadding(std::uint32_t nbytes) { offset_ += nbytes; }

    // Reset position to an absolute byte offset (used to re-anchor after a
    // packet whose declared length differs from the bits actually consumed).
    void seekByte(std::size_t byteOffset) { offset_ = byteOffset; bitsUsed_ = 0; }

    const std::uint8_t* rawData() const { return mem_; }

private:
    const std::uint8_t* mem_;
    std::size_t size_;
    std::size_t offset_;
    unsigned bitsUsed_;
};

// Unary leading-run VLC used by the GCLI prediction/significance sub-packets.
//
// SVT's vlc_reader loads the stream bit-INVERTED and counts leading zeros to a
// terminating one, then returns (run - 1). Equivalently, in the original
// (non-inverted) stream a symbol is a run of `1` bits terminated by a `0`, and
// the decoded value is the number of leading ones. SVT caps a valid run at 32
// bits (res in [1,32]); no terminator inside 32 bits is a bitstream error,
// signalled here by returning -1.
//
// `bitBudget` bounds how many bits may be consumed (the precinct's remaining
// bits); past it the stream is treated as zero-filled, which — since a real
// terminator is a `0` — ends the current symbol.
inline int readVlcLeadingRun(BitReader& br, std::uint64_t bitBudget) {
    int run = 0;
    while (true) {
        if (run >= 32) return -1;                 // no terminator within 32 bits
        if (bitBudget == 0 || !br.enoughBits(1)) return run;  // zero-fill terminates
        --bitBudget;
        if (br.readBit() == 0) return run;         // terminating zero consumed
        ++run;
    }
}

}  // namespace jpegxs
}  // namespace pomraw

#endif  // POMRAW_JPEGXS_BITREADER_H
