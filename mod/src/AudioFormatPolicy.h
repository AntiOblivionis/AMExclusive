#pragma once

#include <cmath>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <optional>

namespace ammod::audio {

inline constexpr std::uint32_t kLinearPcm = 0x6C70636D; // 'lpcm'
inline constexpr std::uint32_t kFormatFlagIsFloat = 1u << 0;
inline constexpr std::uint32_t kFormatFlagIsSignedInteger = 1u << 2;
inline constexpr std::uint32_t kFormatFlagIsNonInterleaved = 1u << 5;

struct ApplePcmFormat {
    double sampleRate{};
    std::uint32_t formatId{};
    std::uint32_t formatFlags{};
    std::uint32_t bytesPerPacket{};
    std::uint32_t framesPerPacket{};
    std::uint32_t bytesPerFrame{};
    std::uint32_t channels{};
    std::uint32_t bitsPerChannel{};
};

struct LocalPcmCandidate {
    std::uint32_t sampleRate{};
    std::uint32_t channels{};
    std::uint32_t sourceBitDepth{};
    bool sourceIsFloat{};
};

constexpr bool IsSupportedSourceBitDepth(std::uint32_t bitDepth) noexcept {
    return bitDepth == 16 || bitDepth == 24 || bitDepth == 32;
}

struct BitPerfectFormatTuple final {
    std::uint16_t validBits{};
    std::uint16_t containerBits{};
    constexpr bool operator==(const BitPerfectFormatTuple&) const noexcept = default;
};

struct BitPerfectFormatCandidates final {
    std::array<BitPerfectFormatTuple, 6> values{};
    std::size_t count{};
};

constexpr BitPerfectFormatCandidates SelectBitPerfectFormatCandidates(
    std::uint32_t sourceBitDepth, bool localFloat32 = false) noexcept {
    if (localFloat32) {
        return sourceBitDepth == 32
            ? BitPerfectFormatCandidates{{{{32, 32}}}, 1}
            : BitPerfectFormatCandidates{};
    }
    switch (sourceBitDepth) {
    // Prefer a source-width valid-bit declaration, then widen the endpoint
    // declaration without changing source precision. Runtime preserves the
    // original depth in every candidate's sourceValidBits; the canonical PCM32
    // mapper/packer leaves the additional low bits zero, with no rounding.
    case 16: return {{{{16, 16}, {16, 24}, {16, 32},
                       {24, 24}, {24, 32}, {32, 32}}}, 6};
    case 24: return {{{{24, 24}, {24, 32}, {32, 32}}}, 3};
    case 32: return {{{{32, 32}}}, 1};
    default: return {};
    }
}

// Stable IPC codes, independent of the automatic negotiation order.
// Code zero means automatic. The INI and UI both use the textual form.
struct OutputOverrideChoice {
    std::wstring_view text;
    BitPerfectFormatTuple format;
};

inline constexpr std::array<OutputOverrideChoice, 7> kOutputOverrides{{
    {L"", {}}, {L"16/16", {16, 16}}, {L"16/24", {16, 24}}, {L"16/32", {16, 32}},
    {L"24/24", {24, 24}}, {L"24/32", {24, 32}}, {L"32/32", {32, 32}},
}};

struct OutputOverrides {
    std::uint8_t for16{};
    std::uint8_t for24{};
};

constexpr bool IsOutputOverrideValid(std::uint32_t sourceBits, std::uint8_t code) noexcept {
    return (sourceBits == 16 || sourceBits == 24) && code < kOutputOverrides.size() &&
        (code == 0 || kOutputOverrides[code].format.validBits >= sourceBits);
}

constexpr std::optional<std::uint8_t> ParseOutputOverride(
    std::uint32_t sourceBits, std::wstring_view text) noexcept {
    for (std::uint8_t code = 0; code < kOutputOverrides.size(); ++code) {
        if (kOutputOverrides[code].text == text && IsOutputOverrideValid(sourceBits, code))
            return code;
    }
    return std::nullopt;
}

constexpr std::uint8_t OverrideForSource(OutputOverrides overrides, std::uint32_t sourceBits) noexcept {
    const auto code = sourceBits == 16 ? overrides.for16 : overrides.for24;
    return IsOutputOverrideValid(sourceBits, code) ? code : 0;
}

constexpr bool IsUnsupportedLocalInt32(std::uint32_t formatId,
                                       std::uint32_t formatFlags,
                                       std::uint32_t sourceBitDepth) noexcept {
    return formatId == kLinearPcm && sourceBitDepth == 32 &&
           (formatFlags & kFormatFlagIsFloat) == 0 &&
           (formatFlags & kFormatFlagIsSignedInteger) != 0;
}

static_assert(ParseOutputOverride(16, L"") == 0 && ParseOutputOverride(24, L"") == 0);
static_assert(ParseOutputOverride(16, L"24/32") == 5 && ParseOutputOverride(24, L"24/32") == 5);
static_assert(!ParseOutputOverride(24, L"16/16") && !ParseOutputOverride(16, L"24/16"));
static_assert(!ParseOutputOverride(16, L"24/320") && !ParseOutputOverride(24, L"2432"));
static_assert(OverrideForSource({1, 5}, 32) == 0);
static_assert(SelectBitPerfectFormatCandidates(16).count == 6);
static_assert(SelectBitPerfectFormatCandidates(16).values[0] == BitPerfectFormatTuple{16, 16});
static_assert(SelectBitPerfectFormatCandidates(16).values[1] == BitPerfectFormatTuple{16, 24});
static_assert(SelectBitPerfectFormatCandidates(16).values[2] == BitPerfectFormatTuple{16, 32});
static_assert(SelectBitPerfectFormatCandidates(16).values[3] == BitPerfectFormatTuple{24, 24});
static_assert(SelectBitPerfectFormatCandidates(16).values[4] == BitPerfectFormatTuple{24, 32});
static_assert(SelectBitPerfectFormatCandidates(16).values[5] == BitPerfectFormatTuple{32, 32});
static_assert(SelectBitPerfectFormatCandidates(24).count == 3);
static_assert(SelectBitPerfectFormatCandidates(24).values[0] == BitPerfectFormatTuple{24, 24});
static_assert(SelectBitPerfectFormatCandidates(24).values[1] == BitPerfectFormatTuple{24, 32});
static_assert(SelectBitPerfectFormatCandidates(24).values[2] == BitPerfectFormatTuple{32, 32});
static_assert(SelectBitPerfectFormatCandidates(32, true).count == 1);
static_assert(SelectBitPerfectFormatCandidates(32, true).values[0] == BitPerfectFormatTuple{32, 32});
static_assert(SelectBitPerfectFormatCandidates(20).count == 0);

constexpr bool PreferExistingCompressedCandidate(std::uint32_t existingFormat,
                                                  std::uint32_t existingRate,
                                                  std::uint32_t existingChannels,
                                                  std::uint64_t existingAgeMs,
                                                  std::uint32_t localRate,
                                                  std::uint32_t localChannels) noexcept {
    return existingFormat != 0 && existingFormat != kLinearPcm && existingAgeMs <= 2000 &&
           existingRate == localRate && existingChannels == localChannels;
}

inline bool IsSaneLinearPcm(const ApplePcmFormat& format) noexcept {
    if (format.formatId != kLinearPcm || format.sampleRate < 8000.0 ||
        format.sampleRate > 768000.0 || format.channels != 2 ||
        !IsSupportedSourceBitDepth(format.bitsPerChannel) ||
        format.framesPerPacket != 1 || format.bytesPerFrame == 0 ||
        format.bytesPerPacket != format.bytesPerFrame) {
        return false;
    }
    const bool isFloat = (format.formatFlags & kFormatFlagIsFloat) != 0;
    const bool isSignedInteger = (format.formatFlags & kFormatFlagIsSignedInteger) != 0;
    if (isFloat == isSignedInteger || (isFloat && format.bitsPerChannel != 32)) return false;

    const std::uint32_t storedChannels =
        (format.formatFlags & kFormatFlagIsNonInterleaved) != 0 ? 1u : format.channels;
    const std::uint32_t minimumBytes =
        ((format.bitsPerChannel + 7u) / 8u) * storedChannels;
    const std::uint32_t maximumBytes = 4u * storedChannels;
    return format.bytesPerFrame >= minimumBytes && format.bytesPerFrame <= maximumBytes;
}

inline bool TryClassifyLocalPcmCandidate(const ApplePcmFormat& source,
                                         const ApplePcmFormat& destination,
                                         LocalPcmCandidate& candidate) noexcept {
    if (!IsSaneLinearPcm(source) || !IsSaneLinearPcm(destination)) return false;
    if ((destination.formatFlags & kFormatFlagIsFloat) == 0 ||
        destination.bitsPerChannel != 32) {
        return false;
    }
    const double roundedRate = std::floor(source.sampleRate + 0.5);
    if (std::fabs(source.sampleRate - roundedRate) > 0.01) return false;
    candidate.sampleRate = static_cast<std::uint32_t>(roundedRate);
    candidate.channels = source.channels;
    candidate.sourceBitDepth = source.bitsPerChannel;
    candidate.sourceIsFloat = (source.formatFlags & kFormatFlagIsFloat) != 0;
    return true;
}

} // namespace ammod::audio
