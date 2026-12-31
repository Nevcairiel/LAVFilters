// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone tests for the splitter's ARIB seek metadata. No media files required.
#include "../../demuxer/Demuxers/ARIBCaption.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{
using Bytes = std::vector<uint8_t>;

void Check(bool condition, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "ARIB parser check failed at line %d\n", line);
        std::exit(1);
    }
}
#define CHECK(condition) Check((condition), __LINE__)

void Append(Bytes &data, const Bytes &bytes)
{
    CHECK(bytes.size() < 256);
    data.insert(data.end(), {0, 0, uint8_t(bytes.size())});
    data.insert(data.end(), bytes.begin(), bytes.end());
}

void Seal(Bytes &packet)
{
    const auto crc = ARIB::detail::Crc(packet.data() + 3 + (packet[2] & 15), packet.data() + packet.size() - 2);
    packet[packet.size() - 2] = uint8_t(crc >> 8);
    packet.back() = uint8_t(crc);
}

Bytes Packet(uint8_t id, const Bytes &body, Bytes prefix = {0x3f})
{
    Bytes packet{0x80, 0xff, 0xf0, uint8_t(id << 2), 0, 0, 0, 0};
    Append(prefix, body);
    packet[7] = uint8_t(prefix.size());
    packet.insert(packet.end(), prefix.begin(), prefix.end());
    packet.insert(packet.end(), {0, 0});
    Seal(packet);
    return packet;
}

void Unit(Bytes &body, const Bytes &statement, uint8_t type = 0x20)
{
    body.insert(body.end(), {0x1f, type});
    Append(body, statement);
}

ARIB::PacketInfo Parse(const Bytes &packet, bool valid = true)
{
    ARIB::PacketInfo info;
    info.text = true;
    CHECK(ARIB::Parse(packet.data(), packet.size(), info) == valid);
    if (!valid)
        CHECK(!info.text && !info.management && !info.clear && !info.drcs && !info.languageTag && !info.language[0] &&
              info.durationMs == -1);
    return info;
}

void CannotReplay(Bytes packet)
{
    const Bytes original = packet;
    auto info = Parse(packet);
    CHECK(!info.replayable && info.durationMs == -1);
    CHECK(!ARIB::RetargetTime(packet.data(), packet.size(), 100) && packet == original);
}
} // namespace

int main()
{
    // Two complete broadcast packets, including their original CRCs.
    const Bytes management{0x80, 0xff, 0xf0, 0x80, 0, 0, 0, 10, 0x3f, 1, 0x1a, 'j', 'p', 'n', 0x80, 0, 0, 0, 0xe4, 0x6a};
    const Bytes clear{0x80, 0xff, 0xf0, 0x84, 0, 0, 0, 10, 0x3f, 0, 0, 6, 0x1f, 0x20, 0, 0, 1, 0x0c, 0xb2, 0x1c};
    auto info = Parse(management);
    CHECK(info.replayable && info.management && info.groupB && info.languageTag == 1 && std::strcmp(info.language, "jpn") == 0);
    CHECK(!info.clear && !info.text && !info.drcs && info.durationMs == -1);
    info = Parse(clear);
    CHECK(info.replayable && !info.management && info.groupB && info.languageTag == 1 && info.clear && !info.text);

    Bytes drcs;
    Unit(drcs, {0x0c, 0x9d, 0x20, 0x76, 0x0c}, 0x30);
    Unit(drcs, {0x41}, 0x31);
    auto packet = Packet(0, drcs, {0xbf, 0, 0, 0, 0, 0, 2, 0x3c, 0, 'e', 'n', 'g', 0x80, 0x1a, 'j', 'p', 'n', 0x80});
    packet[2] = 0xf2;
    packet.insert(packet.begin() + 3, {0x0c, 0x0c});
    info = Parse(packet);
    CHECK(info.management && !info.groupB && info.languageTag == 2 && std::strcmp(info.language, "eng") == 0);
    CHECK(!info.replayable && info.drcs && !info.text && !info.clear && info.durationMs == -1);
    auto utf = management;
    utf[14] |= 4; // TCS=1
    Seal(utf);
    info = Parse(utf);
    CHECK(!info.replayable && info.management && std::strcmp(info.language, "jpn") == 0);
    info = Parse(Packet(8, drcs));
    CHECK(!info.management && info.languageTag == 8 && info.drcs && !info.text && !info.clear);

    Bytes controls;
    Unit(controls, {0x9b, '7', ' ', 'S', 0x1b, 0x24, 0x28, 0x20, 0x40, 0x1d, 0x61, 0x1c, 0x9d, 0x0c, 0x90, 0x20,
                    0x44, 0x90, 0x51, 0x92, 0x20, 0x41, 0x16, 0x40, 0x98, 0x41});
    info = Parse(Packet(2, controls, {0x7f, 0, 0, 0, 0, 0}));
    CHECK(!info.replayable && info.languageTag == 2 && !info.text && !info.clear && info.durationMs == -1);
    Unit(controls, {0x0c});
    Unit(controls, {0x41, 0x42, 0xa2});
    info = Parse(Packet(1, controls));
    CHECK(info.replayable && info.text && info.clear && info.durationMs == -1);
    Unit(controls, {0x9d, 0x20, 0x76, 0x0c});
    packet = Packet(1, controls);
    info = Parse(packet);
    CHECK(info.replayable && info.text && info.clear && info.durationMs == 5400);
    const Bytes original = packet;
    CHECK(!ARIB::RetargetTime(packet.data(), packet.size(), 0));
    CHECK(!ARIB::RetargetTime(packet.data(), packet.size(), 5401));
    CHECK(packet == original);
    CHECK(ARIB::RetargetTime(packet.data(), packet.size(), 1));
    CHECK(Parse(packet).durationMs == 100);

    // 21 * 6.3 s + 4 s. Keep the packet size and all fields except TIME parameters and CRC.
    Bytes time, body;
    for (int i = 0; i < 21; ++i)
        time.insert(time.end(), {0x9d, 0x20, 0x7f});
    time.insert(time.end(), {0x9d, 0x20, 0x68, 0x0c});
    Unit(body, {0x0c, 0x7d, 0x7a});
    Unit(body, time);
    packet = Packet(0x21, body);
    CHECK(Parse(packet).durationMs == 136300);
    for (int ms : {1, 100, 101, 4001, 6300, 10300, 136299, 136300})
    {
        Bytes copy = packet;
        CHECK(ARIB::RetargetTime(copy.data(), copy.size(), ms));
        CHECK(Parse(copy).durationMs == (ms + 99) / 100 * 100);
        for (size_t i = 0; i < packet.size() - 2; ++i)
            if (packet[i] != copy[i])
                CHECK(i >= packet.size() - time.size() && (packet.size() - 4 - i) % 3 == 0);
    }

    // Unsupported timing must not be mistaken for an indefinitely visible cue.
    for (const Bytes &statement : {Bytes{0x41, 0x9d, 0x20, 0x47}, Bytes{0x41, 0x9d, 0x20, 0x47, 0x0c, 0xa2},
                                   Bytes{0x9d, 0x20, 0x47, 0x41, 0x9d, 0x20, 0x44, 0x0c},
                                   Bytes{0x41, 0x9d, 0x20, 0x40, 0x0c}, Bytes{0x41, 0x9d, 0x28, 0x45},
                                   Bytes{0x95, 0x40, 0x9d, 0x20, 0x45, 0x0c}, Bytes{0x8f, 0x41}})
    {
        body.clear();
        Unit(body, statement);
        CannotReplay(Packet(1, body));
    }
    body.clear();
    Unit(body, {0x0c, 0xa2, 0x9d, 0x20, 0x45, 0x0c});
    CHECK(Parse(Packet(1, body)).durationMs == 500);
    CannotReplay(Packet(1, body, {0x7f, 0, 0, 0, 0, 0})); // STM
    Unit(body, {0x41}, 0x30);
    CannotReplay(Packet(1, body)); // Trailing DRCS data
    body.clear();
    Unit(body, {0x0c, 0xa2, 0x9d, 0x20, 0x45});
    Unit(body, {0x9d, 0x20, 0x44, 0x0c});
    CannotReplay(Packet(1, body)); // TIME split over units
    body.clear();
    Unit(body, {0xa2}, 0x35); // Bitmap data is opaque to the text scanner.
    CannotReplay(Packet(1, body));

    CHECK(!ARIB::Parse(nullptr, 100, info));
    for (size_t n = 0; n < packet.size(); ++n)
        CHECK(!ARIB::Parse(packet.data(), n, info));
    packet.back() ^= 1;
    const Bytes corrupt = packet;
    Parse(packet, false);
    CHECK(!ARIB::RetargetTime(packet.data(), packet.size(), 1000) && packet == corrupt);
    for (size_t i : {0, 1, 2, 4, 5, 7, 11, 12, 16})
    {
        Bytes bad = clear;
        bad[i] ^= 1;
        Seal(bad);
        Parse(bad, false);
    }
    Parse(Packet(0, {}, {0x3f, 1}), false);
    Parse(Packet(9, {}), false);
    Parse(Packet(0x10, {}), false);
    Parse(Packet(1, {}, {0xbf}), false);
    for (const Bytes &statement : {Bytes{0x1b}, Bytes{0x9b, '7', ' '}, Bytes{0x1c, 0x42}, Bytes{0x90, 0x20},
                                   Bytes{0x19, 0x0c}, Bytes{0x1d, 0x9d, 0x20, 0x47, 0x0c}, Bytes{0x95},
                                   Bytes{0x9d, 0x20}, Bytes{0x9d, 0x20, 0x0c}})
    {
        body.clear();
        Unit(body, statement);
        Parse(Packet(1, body), false);
    }
    std::puts("ARIB parser checks passed.");
    return 0;
}
