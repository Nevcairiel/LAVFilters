// SPDX-License-Identifier: GPL-2.0-or-later
// ARIB STD-B24 8-bit caption metadata for seek recovery. Never decode or re-encode glyphs here.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace ARIB
{
struct PacketInfo
{
    bool management = false, clear = false, text = false, drcs = false;
    bool groupB = false;
    bool replayable = true; // Safe to reconstruct at a new PTS. Independent of normal packet delivery.
    unsigned languageTag = 0; // 1..8, including the first announced language of a management group
    char language[4] = {};
    int64_t durationMs = -1;
};

namespace detail
{
inline unsigned Read24(const uint8_t *p)
{
    return (p[0] << 16) | (p[1] << 8) | p[2];
}

// ARIB data_group CRC-16, initial value zero, including the group header.
inline uint16_t Crc(const uint8_t *p, const uint8_t *end)
{
    uint16_t crc = 0;
    while (p < end)
    {
        crc ^= uint16_t(*p++ << 8);
        for (int i = 0; i < 8; ++i)
            crc = uint16_t((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
    }
    return crc;
}

inline bool SimpleControl(uint8_t code)
{
    return code == 0 || (code >= 0x07 && code <= 0x0f) || code == 0x18 || code == 0x1e || code == 0x1f ||
           (code >= 0x7f && code <= 0x8a) || code == 0x99 || code == 0x9a;
}

// Only a contiguous suffix of relative TIME commands followed by CS is safe to shorten.
// Skip control parameters, including escape sequences and the default SS3 macros.
inline bool Statement(const uint8_t *p, const uint8_t *end, PacketInfo &info)
{
    while (p < end)
    {
        const uint8_t code = *p++;
        int skip = 0;
        switch (code)
        {
        case 0x0c: // CS
            info.clear = true;
            break;
        case 0x1b: // ESC
        case 0x9b: // CSI
        {
            const int finalMin = code == 0x1b ? 0x30 : 0x40;
            while (p < end && *p >= 0x20 && *p < finalMin)
                ++p;
            if (p == end || *p < finalMin || *p > 0x7e)
                return false;
            ++p;
            break;
        }
        case 0x19: // SS2
        case 0x1d: // SS3
            if (p == end || *p < 0x21 || *p > 0x7e)
                return false;
            if (code == 0x1d && *p >= 0x60 && *p <= 0x6f)
                ++p;
            break;
        case 0x1c: // APS
            skip = 2;
            break;
        case 0x90: // COL
        case 0x92: // CDC
            skip = p < end && *p == 0x20 ? 2 : 1;
            break;
        case 0x16: // PAPF
        case 0x8b: // SZX
        case 0x91: // FLC
        case 0x93: // POL
        case 0x94: // WMM
        case 0x97: // HLC
        case 0x98: // RPC
            skip = 1;
            break;
        case 0x95: // Do not scan a macro body as caption text.
            info.replayable = false;
            return p != end;
        case 0x9d: // TIME
        {
            int64_t ms = 0;
            for (;;)
            {
                if (end - p < 2)
                    return false;
                if (p[0] != 0x20) // Non-relative timing cannot be moved to a new PTS.
                {
                    info.replayable = false;
                    return true;
                }
                if (p[1] < 0x40 || p[1] > 0x7f)
                    return false;
                ms += (p[1] & 0x3f) * 100;
                p += 2;
                if (p == end || *p != 0x9d)
                    break;
                ++p;
            }
            if (info.text && end - p == 1 && *p == 0x0c && ms > 0)
                info.durationMs = ms;
            else
                info.replayable = false;
            break;
        }
        default:
            if ((code >= 0x20 && code <= 0x7e) || (code >= 0xa0 && code <= 0xfe))
                info.text = true;
            else if (!SimpleControl(code))
            {
                info.replayable = false; // Unknown control, possibly with parameters.
                return true;
            }
            break;
        }
        if (end - p < skip)
            return false;
        p += skip;
    }
    return true;
}
} // namespace detail

// FFmpeg AVPacket payload, without a PES header. Unrecognized packets must still pass through.
inline bool Parse(const uint8_t *data, size_t size, PacketInfo &info)
{
    info = {};
    if (!data || size < 3 || data[0] != 0x80 || data[1] != 0xff)
        return false;
    const size_t header = 3 + (data[2] & 0x0f);
    if (size < header + 8)
        return false;
    const uint8_t *group = data + header;
    const size_t length = (group[3] << 8) | group[4];
    const unsigned id = group[0] >> 2;
    if (length != size - header - 7 || group[1] || group[2] || (id & 0x10) || (id & 15) > 8 ||
        detail::Crc(group, data + size) != 0)
        return false; // Require one complete, unlinked group with a valid CRC.

    PacketInfo result;
    result.groupB = (id & 0x20) != 0;
    result.languageTag = id & 15;
    result.management = result.languageTag == 0;
    const uint8_t *p = group + 5;
    const uint8_t *end = p + length;
    const unsigned tmd = *p++ >> 6;
    if (tmd == 3)
        return false;
    result.replayable = tmd == 0; // No additional real-time/offset clock to reconstruct.
    if (tmd == 2 || (!result.management && tmd == 1))
    {
        if (end - p < 5)
            return false;
        p += 5; // OTM or STM
    }
    if (result.management)
    {
        if (p == end || !*p || *p > 8)
            return false;
        const unsigned count = *p++;
        for (unsigned i = 0; i < count; ++i)
        {
            if (end - p < 5)
                return false;
            const unsigned tag = *p >> 5;
            const unsigned dmf = *p++ & 15;
            if (dmf >= 12 && dmf <= 14)
                ++p; // DC
            if (end - p < 4)
                return false;
            if (!i)
            {
                result.languageTag = tag + 1;
                if (p[3] & 0x0c) // TCS: this scanner understands the 8-bit code only.
                    result.replayable = false;
                for (int n = 0; n < 3; ++n)
                {
                    if (p[n] < 'a' || p[n] > 'z')
                        return false;
                    result.language[n] = char(p[n]);
                }
            }
            p += 4;
        }
    }

    if (end - p < 3 || detail::Read24(p) != size_t(end - p - 3))
        return false;
    p += 3;
    while (p < end)
    {
        if (end - p < 5 || p[0] != 0x1f)
            return false;
        const unsigned type = p[1];
        const unsigned bytes = detail::Read24(p + 2);
        p += 5;
        if (bytes > size_t(end - p))
            return false;
        if (result.durationMs >= 0)
            result.replayable = false; // Another unit follows the timed clear.
        if (type == 0x30 || type == 0x31)
            result.drcs = true;
        else if (!result.management && type == 0x20)
        {
            if (!detail::Statement(p, p + bytes, result))
                return false;
        }
        else
            result.replayable = false; // Other units may replace or alter the visible screen.
        p += bytes;
    }
    if (!result.replayable)
        result.durationMs = -1;
    info = result;
    return true;
}

// For a private copy replayed after a seek. Preserve all lengths and TIME opcodes.
inline bool RetargetTime(uint8_t *data, size_t size, int64_t remainingMs)
{
    PacketInfo info;
    if (remainingMs <= 0 || !Parse(data, size, info) || !info.replayable || remainingMs > info.durationMs)
        return false;
    int64_t ticks = (remainingMs + 99) / 100;
    int64_t original = info.durationMs / 100;
    uint8_t *crc = data + size - 2;
    uint8_t *p = crc - 1; // Parse established a terminal TIME...CS sequence.
    while (original > 0)
    {
        p -= 3;
        const int previous = p[2] & 0x3f;
        original -= previous;
        const int use = ticks < previous ? int(ticks) : previous;
        p[2] = uint8_t(0x40 | use);
        ticks -= use;
    }
    const uint16_t updated = detail::Crc(data + 3 + (data[2] & 15), crc);
    crc[0] = uint8_t(updated >> 8);
    crc[1] = uint8_t(updated);
    return true;
}
} // namespace ARIB
