#ifndef AEREBORN_CORE_UTF8_H
#define AEREBORN_CORE_UTF8_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace aereborn
{

constexpr std::size_t utf8_sequence_length(unsigned char lead) noexcept
{
    if (lead < 0x80)
        return 1;
    if (lead >= 0xC2 && lead <= 0xDF)
        return 2;
    if (lead >= 0xE0 && lead <= 0xEF)
        return 3;
    if (lead >= 0xF0 && lead <= 0xF4)
        return 4;
    return 0;
}

inline bool decode_utf8(const std::string &text, std::size_t pos, std::uint32_t &cp, std::size_t &len) noexcept
{
    if (pos >= text.size())
        return false;
    const auto lead = static_cast<unsigned char>(text[pos]);
    const auto length = utf8_sequence_length(lead);
    if (length == 0 || length > text.size() - pos)
        return false;
    if (length == 1)
    {
        cp = lead;
        len = length;
        return true;
    }

    auto value = static_cast<std::uint32_t>(lead & (0x7F >> length));
    for (std::size_t i = 1; i < length; ++i)
    {
        const auto byte = static_cast<unsigned char>(text[pos + i]);
        if ((byte & 0xC0) != 0x80)
            return false;
        value = (value << 6) | (byte & 0x3F);
    }
    constexpr std::uint32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
    if (value < minimum[length] || (value >= 0xD800 && value <= 0xDFFF) || value > 0x10FFFF)
        return false;

    cp = value;
    len = length;
    return true;
}

inline bool is_unsafe_codepoint(std::uint32_t cp) noexcept
{
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F))
        return true;
    if ((cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069))
        return true;
    return false;
}

} // namespace aereborn

#endif
