// ppp(pomraw) TiffMetadataReader，原样摘自 pomraw/src/raw_decoder.cpp（见 README.md 的 commit），
// 供场景线性管线读取 RAW 私有 TIFF/MakerNote 标签。RT 文件名为 UTF-8。
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#ifdef _WIN32
#include <filesystem>
#endif
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ppp_compat {

struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

inline // Drop NUL padding and surrounding blanks from a fixed-width metadata string.
std::string trimmed_ascii(std::string value)
{
    const std::size_t terminator = value.find('\0');
    if (terminator != std::string::npos) value.resize(terminator);
    const auto blank = [](unsigned char character) {
        return std::isspace(character) != 0;
    };
    std::size_t begin = 0;
    while (begin < value.size() &&
           blank(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    std::size_t end = value.size();
    while (end > begin && blank(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

class TiffMetadataReader {
public:
    struct BinaryTagValue {
        std::vector<std::uint8_t> bytes;
        std::uint64_t fileOffset = 0;
    };

    explicit TiffMetadataReader(
        const std::string& path,
        bool acceptPanasonicMagic = false)
#ifdef _WIN32
        : input_(std::filesystem::u8path(path), std::ios::binary)
#else
        : input_(path, std::ios::binary)
#endif
    {
        if (!input_) return;
        input_.seekg(0, std::ios::end);
        const std::streampos end = input_.tellg();
        if (end <= 0) return;
        size_ = static_cast<std::uint64_t>(end);
        std::array<unsigned char, 8> header{};
        if (!read_at(0, header.data(), header.size())) return;
        little_ = header[0] == 'I' && header[1] == 'I';
        const bool big = header[0] == 'M' && header[1] == 'M';
        if (!little_ && !big) return;
        // Panasonic RW2 is TIFF-shaped but stamps where TIFF puts 42,
        // so the ordinary check rejects it. Only the RW2 call sites opt in.
        const std::uint16_t magic = u16(header.data() + 2);
        if (magic != 42 && !(acceptPanasonicMagic && magic == 85)) return;
        firstIfd_ = u32(header.data() + 4);
        valid_ = firstIfd_ != 0;
    }

    std::optional<Rect> default_crop(int rawWidth, int rawHeight)
    {
        if (!valid_ || rawWidth <= 0 || rawHeight <= 0) return std::nullopt;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            std::optional<std::array<std::uint64_t, 2>> origin;
            std::optional<std::array<std::uint64_t, 2>> cropSize;
            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                if (!read_at(
                        entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                        entry.data(), entry.size())) {
                    break;
                }
                const std::uint16_t tag = u16(entry.data());
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                } else if (tag == 50719 || tag == 50720) {
                    const auto values = unsigned_values(entry);
                    if (!values.has_value() || values->size() < 2) continue;
                    const std::array<std::uint64_t, 2> pair{
                        {(*values)[0], (*values)[1]}};
                    if (tag == 50719)
                        origin = pair;
                    else
                        cropSize = pair;
                }
            }

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
            if (!origin.has_value() || !cropSize.has_value()) continue;
            if ((*origin)[0] > static_cast<std::uint64_t>(rawWidth) ||
                (*origin)[1] > static_cast<std::uint64_t>(rawHeight) ||
                (*cropSize)[0] == 0 || (*cropSize)[1] == 0 ||
                (*cropSize)[0] > static_cast<std::uint64_t>(rawWidth) ||
                (*cropSize)[1] > static_cast<std::uint64_t>(rawHeight) ||
                (*origin)[0] + (*cropSize)[0] >
                    static_cast<std::uint64_t>(rawWidth) ||
                (*origin)[1] + (*cropSize)[1] >
                    static_cast<std::uint64_t>(rawHeight)) {
                continue;
            }
            return Rect{
                static_cast<int>((*origin)[0]), static_cast<int>((*origin)[1]),
                static_cast<int>((*cropSize)[0]),
                static_cast<int>((*cropSize)[1])};
        }
        return std::nullopt;
    }

    // True when the tag id appears in any linked or SubIFD-referenced IFD.
    // Used for the Leaf PKTS presence guard: the builder's byte flag has a
    // single producer, the keyed-block parser, whose only caller is the
    // handler for TIFF tag 0x8606, so tag presence is the flag.
    bool tag_present(std::uint16_t targetTag)
    {
        if (!valid_) return false;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;
            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                if (!read_at(
                        entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                        entry.data(), entry.size())) {
                    break;
                }
                const std::uint16_t tag = u16(entry.data());
                if (tag == targetTag) return true;
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                }
            }
            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return false;
    }

    // Samsung SRW smart-range flag. Two producers, selected by model family:
    // NX20-generation bodies store MakerNote tag 0xa012 (SHORT, count 1) and
    // the flag is value != 0; the NX10/NX11 pair instead carries a large
    // firmware block in MakerNote tag 0x0060 (UNDEFINED, count >= 0xbb9) and
    // the flag is the byte at offset 0x9a1 inside that block. A file carries
    // at most one of the two producers, so both are tried. The NX5 has
    // neither producer and the flag stays at its zero initialization.
    std::optional<bool> samsung_smart_range()
    {
        if (!valid_) return std::nullopt;
        // Locate the Exif IFD from IFD0.
        const std::optional<std::uint32_t> exifIfd =
            first_long_tag_in_ifd(firstIfd_, 0x8769);
        if (!exifIfd.has_value()) return std::nullopt;
        // Locate the MakerNote payload inside the Exif IFD.
        std::array<unsigned char, 2> countBytes{};
        if (!read_at(*exifIfd, countBytes.data(), countBytes.size()))
            return std::nullopt;
        const std::uint32_t count = u16(countBytes.data());
        if (count > 4096) return std::nullopt;
        std::uint32_t makerOffset = 0;
        for (std::uint32_t index = 0; index < count; ++index) {
            std::array<unsigned char, 12> entry{};
            if (!read_at(
                    static_cast<std::uint64_t>(*exifIfd) + 2u +
                        static_cast<std::uint64_t>(index) * 12u,
                    entry.data(), entry.size())) {
                return std::nullopt;
            }
            if (u16(entry.data()) == 0x927c) {
                makerOffset = u32(entry.data() + 8);
                break;
            }
        }
        if (makerOffset == 0) return std::nullopt;
        // The Samsung MakerNote is a plain IFD with standard TIFF offsets.
        if (!read_at(makerOffset, countBytes.data(), countBytes.size()))
            return std::nullopt;
        const std::uint32_t makerCount = u16(countBytes.data());
        if (makerCount > 4096) return std::nullopt;
        for (std::uint32_t index = 0; index < makerCount; ++index) {
            std::array<unsigned char, 12> entry{};
            if (!read_at(
                    static_cast<std::uint64_t>(makerOffset) + 2u +
                        static_cast<std::uint64_t>(index) * 12u,
                    entry.data(), entry.size())) {
                return std::nullopt;
            }
            const std::uint16_t tag = u16(entry.data());
            const std::uint16_t type = u16(entry.data() + 2);
            const std::uint32_t cnt = u32(entry.data() + 4);
            if (tag == 0xa012 && type == 3 && cnt == 1) {
                return u16(entry.data() + 8) != 0;
            }
            if (tag == 0x0060 && type == 7 && cnt >= 0xbb9) {
                unsigned char flag = 0;
                if (!read_at(
                        static_cast<std::uint64_t>(u32(entry.data() + 8)) +
                            0x9a1u,
                        &flag, 1)) {
                    return std::nullopt;
                }
                return flag != 0;
            }
        }
        return std::nullopt;
    }

    // True when the Exif IFD publishes a usable ISOSpeedRatings (0x8827).
    // dng_exif fills fISOSpeedRatings[0] from this tag, and every private
    // MakerNote producer that also writes the field is gated on it still being
    // zero, so a present non-zero tag is what makes the MakerNote path
    // unreachable rather than merely redundant.
    bool exif_iso_speed_ratings_present()
    {
        if (!valid_) return false;
        const auto exifIfd = first_long_tag_in_ifd(firstIfd_, 0x8769);
        if (!exifIfd.has_value()) return false;
        const auto entry = find_ifd_entry(*exifIfd, 0x8827u);
        if (!entry.has_value()) return false;
        const auto values = unsigned_values(*entry);
        return values.has_value() && !values->empty() && (*values)[0] != 0;
    }

    // Byte 0 of the Nikon MakerNote ISOInfo record (tag 0x0025): the shot
    // sensitivity in twelfths of a stop, where 60 is ISO 100. Bodies that
    // expose Lo/Hi sensitivity expansion write the expanded value here and omit
    // Exif ISOSpeedRatings entirely, which is why this is the only ISO producer
    // such a frame has.
    std::optional<std::uint8_t> nikon_iso_info_sensitivity_code()
    {
        if (!valid_) return std::nullopt;
        const auto exifIfd = first_long_tag_in_ifd(firstIfd_, 0x8769);
        if (!exifIfd.has_value()) return std::nullopt;
        const auto makerEntry = find_ifd_entry(*exifIfd, 0x927cu);
        if (!makerEntry.has_value()) return std::nullopt;
        const std::uint32_t makerCount = u32(makerEntry->data() + 4);
        if (makerCount <= 4u) return std::nullopt;
        const std::uint64_t makerOffset = u32(makerEntry->data() + 8);

        // "Nikon\0" plus a two-byte MakerNote version and two pad bytes, then a
        // complete TIFF header whose offsets are relative to its own start.
        std::array<unsigned char, 18> header{};
        if (!read_at(makerOffset, header.data(), header.size())) {
            return std::nullopt;
        }
        static constexpr unsigned char kSignature[6] = {
            'N', 'i', 'k', 'o', 'n', '\0'};
        if (!std::equal(std::begin(kSignature), std::end(kSignature),
                        header.data())) {
            return std::nullopt;
        }
        const std::uint64_t base = makerOffset + 10u;
        const bool little = header[10] == 'I' && header[11] == 'I';
        if (!little && !(header[10] == 'M' && header[11] == 'M')) {
            return std::nullopt;
        }
        const auto word = [little](const unsigned char* bytes,
                                   std::size_t width) {
            std::uint64_t value = 0;
            for (std::size_t index = 0; index < width; ++index) {
                const std::size_t position = little ? width - 1 - index : index;
                value = (value << 8) | bytes[position];
            }
            return value;
        };
        if (word(header.data() + 12, 2) != 42u) return std::nullopt;
        const std::uint64_t rootIfd = word(header.data() + 14, 4);

        std::array<unsigned char, 2> countBytes{};
        if (!read_at(base + rootIfd, countBytes.data(), countBytes.size())) {
            return std::nullopt;
        }
        const std::uint64_t entryCount = word(countBytes.data(), 2);
        if (entryCount == 0 || entryCount > 4096u) return std::nullopt;
        for (std::uint64_t index = 0; index < entryCount; ++index) {
            std::array<unsigned char, 12> entry{};
            if (!read_at(base + rootIfd + 2u + index * 12u, entry.data(),
                         entry.size())) {
                return std::nullopt;
            }
            if (word(entry.data(), 2) != 0x0025u) continue;
            // UNDEFINED, and long enough to hold the ISO byte plus the two
            // expansion bytes at +4.
            if (word(entry.data() + 2, 2) != 7u) return std::nullopt;
            if (word(entry.data() + 4, 4) < 6u) return std::nullopt;
            unsigned char code = 0;
            if (!read_at(base + word(entry.data() + 8, 4), &code, 1)) {
                return std::nullopt;
            }
            return code;
        }
        return std::nullopt;
    }

    std::optional<std::uint32_t> first_long_tag_in_ifd(
        std::uint32_t ifdOffset,
        std::uint16_t targetTag)
    {
        std::array<unsigned char, 2> countBytes{};
        if (!read_at(ifdOffset, countBytes.data(), countBytes.size()))
            return std::nullopt;
        const std::uint32_t count = u16(countBytes.data());
        if (count > 4096) return std::nullopt;
        for (std::uint32_t index = 0; index < count; ++index) {
            std::array<unsigned char, 12> entry{};
            if (!read_at(
                    static_cast<std::uint64_t>(ifdOffset) + 2u +
                        static_cast<std::uint64_t>(index) * 12u,
                    entry.data(), entry.size())) {
                return std::nullopt;
            }
            if (u16(entry.data()) == targetTag) {
                return u32(entry.data() + 8);
            }
        }
        return std::nullopt;
    }

    std::optional<std::uint16_t> unsigned_short_tag(std::uint16_t targetTag)
    {
        if (!valid_) return std::nullopt;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                if (!read_at(
                        entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                        entry.data(), entry.size())) {
                    break;
                }
                const std::uint16_t tag = u16(entry.data());
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                }
                if (tag != targetTag || u16(entry.data() + 2) != 3 ||
                    u32(entry.data() + 4) != 1) {
                    continue;
                }
                return u16(entry.data() + 8);
            }

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return std::nullopt;
    }

    // DNG WhiteLevel: accepts TIFF type 3 (SHORT) or 4 (LONG),
    // count 1..4, returns the first component. This matches the reference
    // parser,
    // which reads up to SamplesPerPixel components
    // but only the first one participates in the Sony white dispatch.
    std::optional<std::uint32_t> dng_white_level_tag()
    {
        if (!valid_) return std::nullopt;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                if (!read_at(
                        entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                        entry.data(), entry.size())) {
                    break;
                }
                const std::uint16_t tag = u16(entry.data());
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                }
                if (tag != 0xc61du) continue;
                const std::uint16_t type = u16(entry.data() + 2);
                const std::uint32_t cnt = u32(entry.data() + 4);
                if ((type != 3 && type != 4) || cnt == 0 || cnt > 4) continue;
                // Read the first component.
                if (type == 3) {
                    // SHORT — first 2 bytes of value field
                    return static_cast<std::uint32_t>(u16(entry.data() + 8));
                }
                // LONG — first 4 bytes; if count > 1 they are at the offset
                if (cnt == 1) return u32(entry.data() + 8);
                // count > 1: data pointer
                std::array<unsigned char, 4> val{};
                if (!read_at(u32(entry.data() + 8), val.data(), val.size())) {
                    continue;
                }
                return u32(val.data());
            }

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return std::nullopt;
    }

    struct SonyRawIfdInfo {
        int samplesPerPixel = 0;
        int bitsPerSample = 0;
        int photometric = 0;
        std::uint32_t makerBlack0 = 0;
        bool hasReferenceWhite = false;
        double referenceWhite = 0.0;
    };

    // Raw-IFD fields for the Sony ARW builder's white dispatch. The builder
    // copies the parsed-IFD object whose NewSubFileType is 0 (the selection
    // loop tests RawInfo+0xc == 0 before the copy), so this scan is scoped
    // the same way rather than returning the first match from any IFD --
    // IFD0 carries the preview, whose SamplesPerPixel is also 3.
    // Field producers, all in the shared IFD tag parser:
    //   SamplesPerPixel           <- tag 0x115, store +0x54
    //   BitsPerSample[0]          <- tag 0x102, store +0x18 (capped at 32)
    //   PhotometricInterpretation <- tag 0x106, store +0x34
    //   ReferenceBlackWhite[1]    <- tag 0x214 RATIONAL x6, store +0x328
    //   MakerNote black[0]        <- tag 0x7310 SHORT, first word (+0x18d8)
    std::optional<SonyRawIfdInfo> sony_raw_ifd_info()
    {
        if (!valid_) return std::nullopt;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            SonyRawIfdInfo info;
            bool isRawIfd = false;
            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                if (!read_at(
                        entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                        entry.data(), entry.size())) {
                    break;
                }
                const std::uint16_t tag = u16(entry.data());
                const std::uint16_t type = u16(entry.data() + 2);
                const std::uint32_t cnt = u32(entry.data() + 4);
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                    continue;
                }
                if (tag == 0xfeu) {
                    if (const auto values = unsigned_values(entry)) {
                        isRawIfd = !values->empty() && (*values)[0] == 0u;
                    }
                    continue;
                }
                if (tag == 0x115u && type == 3 && cnt == 1) {
                    info.samplesPerPixel = u16(entry.data() + 8);
                    continue;
                }
                if (tag == 0x102u && type == 3 && cnt >= 1 && cnt <= 4) {
                    // first component; counts 1..2 are inline
                    if (cnt <= 2) {
                        info.bitsPerSample = u16(entry.data() + 8);
                    } else {
                        std::array<unsigned char, 2> value{};
                        if (read_at(
                                u32(entry.data() + 8), value.data(),
                                value.size())) {
                            info.bitsPerSample = u16(value.data());
                        }
                    }
                    continue;
                }
                if (tag == 0x106u && type == 3 && cnt == 1) {
                    info.photometric = u16(entry.data() + 8);
                    continue;
                }
                if (tag == 0x7310u && type == 3 && cnt >= 1) {
                    if (cnt <= 2) {
                        info.makerBlack0 = u16(entry.data() + 8);
                    } else {
                        std::array<unsigned char, 2> value{};
                        if (read_at(
                                u32(entry.data() + 8), value.data(),
                                value.size())) {
                            info.makerBlack0 = u16(value.data());
                        }
                    }
                    continue;
                }
                if (tag == 0x214u && type == 5 && cnt == 6) {
                    // value[1] = second rational = channel-0 white
                    std::array<unsigned char, 8> data{};
                    if (read_at(
                            static_cast<std::uint64_t>(u32(entry.data() + 8)) +
                                8u,
                            data.data(), data.size())) {
                        const std::uint32_t numerator = u32(data.data());
                        const std::uint32_t denominator = u32(data.data() + 4);
                        if (denominator != 0) {
                            info.referenceWhite =
                                static_cast<double>(numerator) /
                                static_cast<double>(denominator);
                            info.hasReferenceWhite = true;
                        }
                    }
                    continue;
                }
            }
            if (isRawIfd) return info;

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return std::nullopt;
    }

    std::optional<std::uint32_t> unsigned_long_tag(std::uint16_t targetTag)
    {
        if (!valid_) return std::nullopt;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                if (!read_at(
                        entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                        entry.data(), entry.size())) {
                    break;
                }
                const std::uint16_t tag = u16(entry.data());
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                }
                if (tag != targetTag || u16(entry.data() + 2) != 4 ||
                    u32(entry.data() + 4) != 1) {
                    continue;
                }
                return u32(entry.data() + 8);
            }

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return std::nullopt;
    }

    // Sony SubIFD tag (rational64u[3]) records the ratio AsShotWB /
    // baked-in WB that the sRAW pipeline pre-applied to the demosaiced planes.
    // Sony ARW SubIFD lens-correction arrays (e.g.
    // ChromaticAberrationCorrParams): TIFF type 8 (SSHORT) with a fixed
    // component count whose first element is the payload length. Returns the
    // raw signed values including that leading count element.
    std::optional<std::vector<std::int16_t>> signed_short_array(
        std::uint16_t targetTag,
        std::uint32_t expectedCount)
    {
        if (!valid_ || expectedCount == 0 || expectedCount > 4096) {
            return std::nullopt;
        }
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                if (!read_at(
                        entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                        entry.data(), entry.size())) {
                    break;
                }
                const std::uint16_t tag = u16(entry.data());
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                }
                if (tag != targetTag || u16(entry.data() + 2) != 8 ||
                    u32(entry.data() + 4) != expectedCount) {
                    continue;
                }
                const std::uint64_t byteCount =
                    static_cast<std::uint64_t>(expectedCount) * 2u;
                std::vector<unsigned char> data(byteCount);
                const std::uint64_t valueOffset =
                    byteCount <= 4u
                        ? entriesBegin +
                              static_cast<std::uint64_t>(index) * 12u + 8u
                        : static_cast<std::uint64_t>(u32(entry.data() + 8));
                if (!read_at(valueOffset, data.data(), data.size())) continue;
                std::vector<std::int16_t> result(expectedCount);
                for (std::uint32_t component = 0; component < expectedCount;
                     ++component) {
                    result[component] = static_cast<std::int16_t>(
                        u16(data.data() + component * 2u));
                }
                return result;
            }

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return std::nullopt;
    }

    // The CameraToRIMM inputScale for sRAW is 1 / normalize_max(1 / this
    // ratio). Returns num/den per channel.
    std::optional<std::array<double, 3>> rational_triple(
        std::uint16_t targetTag)
    {
        if (!valid_) return std::nullopt;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                if (!read_at(
                        entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                        entry.data(), entry.size())) {
                    break;
                }
                const std::uint16_t tag = u16(entry.data());
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                }
                if (tag != targetTag || u16(entry.data() + 2) != 5 ||
                    u32(entry.data() + 4) != 3) {
                    continue;
                }
                std::array<unsigned char, 24> data{};
                if (!read_at(u32(entry.data() + 8), data.data(), data.size())) {
                    continue;
                }
                std::array<double, 3> result{};
                for (std::size_t channel = 0; channel < 3; ++channel) {
                    const std::uint32_t numerator =
                        u32(data.data() + channel * 8);
                    const std::uint32_t denominator =
                        u32(data.data() + channel * 8 + 4);
                    if (denominator == 0 || numerator == 0) return std::nullopt;
                    result[channel] = static_cast<double>(numerator) /
                                      static_cast<double>(denominator);
                }
                return result;
            }

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> ascii_tag(std::uint16_t targetTag)
    {
        if (!valid_) return std::nullopt;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                const std::uint64_t entryOffset =
                    entriesBegin + static_cast<std::uint64_t>(index) * 12u;
                if (!read_at(entryOffset, entry.data(), entry.size())) break;
                const std::uint16_t tag = u16(entry.data());
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                }
                if (tag != targetTag || u16(entry.data() + 2) != 2) continue;
                const std::uint32_t byteCount = u32(entry.data() + 4);
                constexpr std::uint32_t kMaximumAsciiTagBytes = 512u;
                if (byteCount == 0 || byteCount > kMaximumAsciiTagBytes) {
                    return std::nullopt;
                }
                std::string value(byteCount, '\0');
                if (byteCount <= 4) {
                    std::copy_n(entry.data() + 8, byteCount, value.data());
                } else if (!read_at(
                               u32(entry.data() + 8), value.data(),
                               byteCount)) {
                    return std::nullopt;
                }
                return trimmed_ascii(value);
            }

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return std::nullopt;
    }

    std::optional<BinaryTagValue> undefined_tag(std::uint16_t targetTag)
    {
        if (!valid_) return std::nullopt;
        std::vector<std::uint32_t> pending{firstIfd_};
        std::unordered_set<std::uint32_t> visited;
        while (!pending.empty() && visited.size() < 64) {
            const std::uint32_t offset = pending.back();
            pending.pop_back();
            if (offset == 0 || !visited.insert(offset).second) continue;
            std::array<unsigned char, 2> countBytes{};
            if (!read_at(offset, countBytes.data(), countBytes.size()))
                continue;
            const std::uint32_t count = u16(countBytes.data());
            if (count > 4096) continue;
            const std::uint64_t entriesBegin =
                static_cast<std::uint64_t>(offset) + 2u;
            const std::uint64_t entriesEnd = entriesBegin + count * 12u;
            if (entriesEnd + 4u > size_) continue;

            for (std::uint32_t index = 0; index < count; ++index) {
                std::array<unsigned char, 12> entry{};
                const std::uint64_t entryOffset =
                    entriesBegin + static_cast<std::uint64_t>(index) * 12u;
                if (!read_at(entryOffset, entry.data(), entry.size())) break;
                const std::uint16_t tag = u16(entry.data());
                if (tag == 330) {
                    if (const auto offsets = unsigned_values(entry)) {
                        for (std::uint64_t value : *offsets) {
                            if (value > 0 &&
                                value <=
                                    std::numeric_limits<std::uint32_t>::max()) {
                                pending.push_back(
                                    static_cast<std::uint32_t>(value));
                            }
                        }
                    }
                }
                if (tag != targetTag || u16(entry.data() + 2) != 7) continue;
                const std::uint32_t byteCount = u32(entry.data() + 4);
                constexpr std::uint32_t kMaximumPrivateTagBytes = 1u << 20;
                if (byteCount == 0 || byteCount > kMaximumPrivateTagBytes) {
                    return std::nullopt;
                }
                BinaryTagValue result;
                result.bytes.resize(byteCount);
                if (byteCount <= 4) {
                    std::copy_n(
                        entry.data() + 8, byteCount, result.bytes.data());
                    result.fileOffset = entryOffset + 8u;
                } else {
                    result.fileOffset = u32(entry.data() + 8);
                    if (!read_at(
                            result.fileOffset, result.bytes.data(),
                            result.bytes.size())) {
                        return std::nullopt;
                    }
                }
                return result;
            }

            std::array<unsigned char, 4> nextBytes{};
            if (read_at(entriesEnd, nextBytes.data(), nextBytes.size())) {
                const std::uint32_t next = u32(nextBytes.data());
                if (next != 0) pending.push_back(next);
            }
        }
        return std::nullopt;
    }

    // Canon CustomFunctions2 record lookup (MakerNote 0x0099). The container is
    // laid out as
    //   [int32 totalBytes][int32 groupCount]
    //   per group: [int32 groupId][int32 groupBytes][int32 tagCount]
    //              then tagCount x [int32 tagId][int32 valueCount][values...]
    // and the reference walker skips the group header with a fixed
    // `position += 8`, advancing between records by `valueCount * 4`, i.e. it
    // never uses groupBytes; this mirrors that. Record 0x0203 is
    // HighlightTonePriority, which is reduced to the boolean `value == 1`.
    std::optional<std::uint32_t> canon_custom_function_value(
        std::uint32_t recordTag)
    {
        const auto container = canon_maker_note_long_array(0x0099u);
        if (!container.has_value() || container->size() < 2) return std::nullopt;
        const std::vector<std::uint32_t>& words = *container;
        std::size_t cursor = 2u;  // past totalBytes and groupCount
        const std::uint32_t groupCount = words[1];
        if (groupCount > 64u) return std::nullopt;
        for (std::uint32_t group = 0; group < groupCount; ++group) {
            if (cursor + 3u > words.size()) return std::nullopt;
            cursor += 2u;  // groupId, groupBytes
            std::uint32_t tagCount = words[cursor++];
            if (tagCount > 1024u) return std::nullopt;
            for (; tagCount != 0u; --tagCount) {
                if (cursor + 2u > words.size()) return std::nullopt;
                const std::uint32_t tag = words[cursor];
                const std::uint32_t valueCount = words[cursor + 1u];
                if (valueCount > words.size() - cursor - 2u) return std::nullopt;
                if (tag == recordTag && valueCount != 0u) {
                    return words[cursor + 2u];
                }
                cursor += 2u + valueCount;
            }
        }
        return std::nullopt;
    }

    // Canon LightingOpt (MakerNote 0x4018), the second producer of the
    // HighlightTonePriority boolean. The reference arm requires TIFF type 4 and
    // count >= 7, then dispatches on the internal model id; that dispatch
    // resolves to only two targets -- this reader and a shared escape -- so the
    // payload offset is a constant int index 3 for every accepting model, and
    // the store is `value != 0`. The model accept/reject split is not modelled
    // here because most Canon bodies have no id available; the count guard
    // already rejects the short three-int records the rejected bodies write.
    std::optional<std::uint32_t> canon_lighting_opt_highlight_tone_priority()
    {
        const auto words = canon_maker_note_long_array(0x4018u);
        if (!words.has_value() || words->size() < 7u) return std::nullopt;
        return (*words)[3];
    }

private:
    std::optional<std::array<unsigned char, 12>> find_ifd_entry(
        std::uint32_t ifdOffset,
        std::uint16_t targetTag)
    {
        std::array<unsigned char, 2> countBytes{};
        if (!read_at(ifdOffset, countBytes.data(), countBytes.size())) {
            return std::nullopt;
        }
        const std::uint32_t count = u16(countBytes.data());
        if (count == 0 || count > 4096) return std::nullopt;
        const std::uint64_t entriesBegin =
            static_cast<std::uint64_t>(ifdOffset) + 2u;
        if (entriesBegin + count * 12u + 4u > size_) return std::nullopt;
        for (std::uint32_t index = 0; index < count; ++index) {
            std::array<unsigned char, 12> entry{};
            if (!read_at(
                    entriesBegin + static_cast<std::uint64_t>(index) * 12u,
                    entry.data(), entry.size())) {
                return std::nullopt;
            }
            if (u16(entry.data()) == targetTag) return entry;
        }
        return std::nullopt;
    }

    // Canon writes its MakerNote as a plain TIFF IFD whose value offsets are
    // relative to the file's TIFF header, so the generic entry reader works
    // once the IFD offset is resolved through ExifIFD (0x8769) -> MakerNote
    // (0x927c). The MakerNote payload always exceeds four bytes, so its value
    // field is a file offset.
    std::optional<std::uint32_t> canon_maker_note_ifd_offset()
    {
        if (!valid_) return std::nullopt;
        const auto exifIfd = first_long_tag_in_ifd(firstIfd_, 0x8769u);
        if (!exifIfd.has_value()) return std::nullopt;
        const auto entry = find_ifd_entry(*exifIfd, 0x927cu);
        if (!entry.has_value()) return std::nullopt;
        if (u32(entry->data() + 4) <= 4u) return std::nullopt;
        return u32(entry->data() + 8);
    }

    // Reads a Canon MakerNote LONG array (TIFF type 4). Returns nullopt when
    // the tag is absent, is not type 4, or its payload is unreadable.
    std::optional<std::vector<std::uint32_t>> canon_maker_note_long_array(
        std::uint16_t targetTag)
    {
        const auto ifd = canon_maker_note_ifd_offset();
        if (!ifd.has_value()) return std::nullopt;
        const auto entry = find_ifd_entry(*ifd, targetTag);
        if (!entry.has_value()) return std::nullopt;
        if (u16(entry->data() + 2) != 4) return std::nullopt;
        const std::uint32_t count = u32(entry->data() + 4);
        constexpr std::uint32_t kMaximumWords = 1u << 16;
        if (count == 0 || count > kMaximumWords) return std::nullopt;
        std::vector<unsigned char> raw(static_cast<std::size_t>(count) * 4u);
        if (count == 1u) {
            std::copy_n(entry->data() + 8, 4u, raw.data());
        } else if (!read_at(u32(entry->data() + 8), raw.data(), raw.size())) {
            return std::nullopt;
        }
        std::vector<std::uint32_t> words(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            words[index] = u32(raw.data() + static_cast<std::size_t>(index) * 4u);
        }
        return words;
    }

    bool read_at(std::uint64_t offset, void* destination, std::size_t count)
    {
        if (!input_ || offset > size_ || count > size_ - offset) return false;
        input_.clear();
        input_.seekg(static_cast<std::streamoff>(offset));
        return static_cast<bool>(input_.read(
            reinterpret_cast<char*>(destination),
            static_cast<std::streamsize>(count)));
    }

    std::uint16_t u16(const unsigned char* bytes) const
    {
        return little_ ? static_cast<std::uint16_t>(
                             bytes[0] | (static_cast<unsigned>(bytes[1]) << 8))
                       : static_cast<std::uint16_t>(
                             (static_cast<unsigned>(bytes[0]) << 8) | bytes[1]);
    }

    std::uint32_t u32(const unsigned char* bytes) const
    {
        return little_ ? static_cast<std::uint32_t>(bytes[0]) |
                             (static_cast<std::uint32_t>(bytes[1]) << 8) |
                             (static_cast<std::uint32_t>(bytes[2]) << 16) |
                             (static_cast<std::uint32_t>(bytes[3]) << 24)
                       : (static_cast<std::uint32_t>(bytes[0]) << 24) |
                             (static_cast<std::uint32_t>(bytes[1]) << 16) |
                             (static_cast<std::uint32_t>(bytes[2]) << 8) |
                             static_cast<std::uint32_t>(bytes[3]);
    }

    std::optional<std::vector<std::uint64_t>> unsigned_values(
        const std::array<unsigned char, 12>& entry)
    {
        const std::uint16_t type = u16(entry.data() + 2);
        const std::uint32_t count = u32(entry.data() + 4);
        std::uint64_t componentSize = 0;
        if (type == 3)
            componentSize = 2;
        else if (type == 4 || type == 13)
            componentSize = 4;
        else if (type == 5)
            componentSize = 8;
        else
            return std::nullopt;
        if (count == 0 || count > 64) return std::nullopt;
        const std::uint64_t byteCount = componentSize * count;
        std::vector<unsigned char> storage(static_cast<std::size_t>(byteCount));
        if (byteCount <= 4) {
            std::copy_n(entry.data() + 8, storage.size(), storage.data());
        } else if (!read_at(
                       u32(entry.data() + 8), storage.data(), storage.size())) {
            return std::nullopt;
        }

        std::vector<std::uint64_t> result;
        result.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            const unsigned char* value =
                storage.data() +
                static_cast<std::size_t>(index) * componentSize;
            if (type == 3) {
                result.push_back(u16(value));
            } else if (type == 4 || type == 13) {
                result.push_back(u32(value));
            } else {
                const std::uint32_t numerator = u32(value);
                const std::uint32_t denominator = u32(value + 4);
                if (denominator == 0 || numerator % denominator != 0) {
                    return std::nullopt;
                }
                result.push_back(numerator / denominator);
            }
        }
        return result;
    }

    std::ifstream input_;
    std::uint64_t size_ = 0;
    std::uint32_t firstIfd_ = 0;
    bool little_ = false;
    bool valid_ = false;
};

} // namespace ppp_compat
