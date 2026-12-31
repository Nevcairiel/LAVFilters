// SPDX-License-Identifier: GPL-2.0-or-later
#include "stdafx.h"
#include "LAVFDemuxer.h"
#include "ARIBCaption.h"

namespace
{
constexpr int64_t MiB = 1024 * 1024;

// FFmpeg's file protocol also accepts UNC paths and mapped drives. Only reopen
// absolute files on local volumes, independent of the spelling of remote URLs.
bool IsLocalFile(const char *path)
{
    if (!path)
        return false;
    if (!_strnicmp(path, "file:", 5))
        path += 5;
    if (!strncmp(path, "\\\\?\\", 4))
        path += 4;
    if (PathGetDriveNumberA(path) < 0 || (path[2] != '\\' && path[2] != '/'))
        return false;
    const char root[] = {path[0], ':', '\\', 0};
    const UINT type = GetDriveTypeA(root);
    return type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_CDROM || type == DRIVE_RAMDISK;
}

// Keep playback's AVIO position, demuxer/parser state and queued A/V packets intact.
// The interrupt callback also bounds av_read_frame when the selected PID goes silent.
struct CaptionProbe
{
    AVFormatContext *ctx = avformat_alloc_context();
    AVIOInterruptCB parent;
    ULONGLONG deadline;
    int64_t limit;

    CaptionProbe(AVIOInterruptCB interrupt, bool metadata)
        : parent(interrupt), deadline(GetTickCount64() + (metadata ? 250 : 1000)), limit((metadata ? 32 : 544) * MiB)
    {
    }

    ~CaptionProbe() { avformat_close_input(&ctx); }

    static int Interrupted(void *opaque)
    {
        auto &probe = *static_cast<CaptionProbe *>(opaque);
        return GetTickCount64() >= probe.deadline ||
               (probe.ctx && probe.ctx->pb && probe.ctx->pb->bytes_read >= probe.limit) ||
               (probe.parent.callback && probe.parent.callback(probe.parent.opaque));
    }

    bool Open(const char *url, int pid)
    {
        const AVInputFormat *format = av_find_input_format("mpegts");
        if (!ctx || !url || !*url || !format)
            return false;
        ctx->flags |= AVFMT_FLAG_NOPARSE | AVFMT_FLAG_NOFILLIN;
        ctx->interrupt_callback = {Interrupted, this};
        ctx->probesize = MiB;
        AVDictionary *options = nullptr;
        int ret = av_dict_set(&options, "protocol_whitelist", "file", 0);
        if (ret >= 0)
            ret = avformat_open_input(&ctx, url, format, &options);
        av_dict_free(&options);
        if (ret < 0)
            return false;
        for (unsigned i = 0; i < ctx->nb_streams; ++i)
            if (ctx->streams[i]->id != pid)
                ctx->streams[i]->discard = AVDISCARD_ALL;
        return true;
    }
};
} // namespace

void CLAVFDemuxer::FlushARIB()
{
    m_aribPreroll.clear();
    m_aribPrerollEndPos = -1;
}

void CLAVFDemuxer::ProbeARIB(AVStream *stream, REFERENCE_TIME target)
{
    if (!m_bMPEGTS || !m_bFileInput || m_pBluRay || !m_avFormat->pb ||
        !(m_avFormat->pb->seekable & AVIO_SEEKABLE_NORMAL) || (m_avFormat->flags & AVFMT_FLAG_NETWORK) ||
        !IsLocalFile(m_avFormat->url))
        return;

    const bool metadata = target == Packet::INVALID_TIME;
    const int64_t position = metadata ? 0 : avio_tell(m_avFormat->pb);
    if (position < 0)
        return;

    CaptionProbe probe(m_avFormat->interrupt_callback, metadata);
    if (!probe.Open(m_avFormat->url, stream->id))
        return;

    if (metadata)
    {
        AVPacket pkt{};
        while (!CaptionProbe::Interrupted(&probe) && av_read_frame(probe.ctx, &pkt) >= 0)
        {
            ARIB::PacketInfo info;
            if (probe.ctx->streams[pkt.stream_index]->id == stream->id && !(pkt.flags & AV_PKT_FLAG_CORRUPT) &&
                ARIB::Parse(pkt.data, pkt.size, info) && info.management)
            {
                av_dict_set(&stream->metadata, "language", info.language, 0);
                break;
            }
            av_packet_unref(&pkt);
        }
        av_packet_unref(&pkt);
        return;
    }

    const int64_t firstPacket = avio_tell(probe.ctx->pb);

    // MPEG-TS uses a wrapping 90 kHz clock. The byte position is only a search hint.
    const int64_t targetPTS = ConvertRTToTimestamp(target, 1, 90000);
    auto copyPacket = [stream](const AVPacket &src, REFERENCE_TIME time) {
        auto packet = std::make_unique<Packet>();
        if (packet->SetData(src.data, src.size) < 0)
            return std::unique_ptr<Packet>();
        packet->StreamId = stream->index;
        packet->bPosition = src.pos;
        packet->bSyncPoint = src.flags & AV_PKT_FLAG_KEY;
        packet->bDiscontinuity = src.flags & AV_PKT_FLAG_CORRUPT;
        packet->rtPTS = packet->rtStart = time;
        packet->rtStop = time + 1;
        return packet;
    };

    // Expand backwards for long music cues. An identical management group at the
    // seam connects two ranges, so the next pass need not read the same data again.
    constexpr int maxWindow = 512;
    int64_t anchor = -1, lastPos = -1;
    int64_t pendingBytes = 0;
    std::unique_ptr<Packet> tailManagement;
    for (int window : {8, 48, 160, 320, maxWindow})
    {
        const int64_t start = std::max<int64_t>(0, position - window * MiB);
        // Reserve extra time only for a long search that is making progress.
        // The 320 and 512 MiB passes can each add 500 ms to the original
        // deadline. Never renew it from the current time or relax the byte cap.
        if (window >= 320 && anchor >= 0 && tailManagement)
            probe.deadline += 500;

        if (av_seek_frame(probe.ctx, -1, start, AVSEEK_FLAG_BYTE) < 0)
            return;
        // FFmpeg byte seeks can report success even if avio_seek failed.
        // A seek to zero may legitimately clamp to the first TS packet.
        const int64_t actual = avio_tell(probe.ctx->pb);
        if (actual < 0 || probe.ctx->pb->error < 0 || actual != std::max<int64_t>(start, firstPacket))
            return;

        std::unique_ptr<Packet> management, statement;
        ARIB::PacketInfo current;
        int64_t firstManagement = -1;
        bool resolved = false, unknown = false, reached = false;
        AVPacket pkt{};
        while (!reached && !CaptionProbe::Interrupted(&probe))
        {
            av_packet_unref(&pkt);
            const int ret = av_read_frame(probe.ctx, &pkt);
            if (ret < 0)
            {
                reached = ret == AVERROR_EOF && anchor < 0;
                break;
            }
            if (probe.ctx->streams[pkt.stream_index]->id != stream->id)
                continue;

            const bool valid = !(pkt.flags & AV_PKT_FLAG_CORRUPT);
            ARIB::PacketInfo info;
            if (anchor >= 0 && pkt.pos >= anchor)
            {
                if (pkt.pos != anchor || !valid || !tailManagement || pkt.size != tailManagement->GetDataSize() ||
                    memcmp(pkt.data, tailManagement->GetData(), pkt.size))
                    break;
                reached = true;
            }

            const int64_t delta = av_compare_mod(pkt.pts, targetPTS, 1ULL << 33);
            if (pkt.pts != AV_NOPTS_VALUE && delta > 0)
            {
                // A PES can precede the seek position even though its presentation
                // time is still in the future. Keep those packets with original PTS
                // and bytes, after the reconstructed screen. The main reader handles
                // everything starting at its own cursor.
                if (anchor < 0 && pkt.pos >= 0 && pkt.pos < position)
                {
                    if (pkt.pos > m_aribPrerollEndPos && pkt.size > 0)
                    {
                        // The probe can cross a clock reset. Do not queue an older
                        // program as future subtitles, or grow an unbounded sample queue.
                        pendingBytes += pkt.size;
                        if (delta > 5 * 90000 || pendingBytes > MiB || m_aribPreroll.size() >= 256)
                        {
                            FlushARIB();
                            break;
                        }
                        auto packet = copyPacket(pkt, ConvertTimestampToRT(targetPTS + delta, 1, 90000));
                        if (!packet)
                            break;
                        m_aribPreroll.push_back(std::move(packet));
                        m_aribPrerollEndPos = pkt.pos;
                    }
                    continue;
                }
                reached = anchor < 0;
                break;
            }
            if (anchor < 0)
                lastPos = pkt.pos;

            const bool parsed = valid && pkt.pts != AV_NOPTS_VALUE && ARIB::Parse(pkt.data, pkt.size, info);
            if (parsed && !info.management && management &&
                (info.groupB != current.groupB || info.languageTag != current.languageTag))
                continue;

            if (!parsed || !info.replayable)
            {
                // Never turn an unrecognized timing sequence into an indefinite cue.
                management.reset();
                statement.reset();
                unknown = true;
                continue;
            }

            if (info.management)
            {
                if (firstManagement < 0)
                    firstManagement = pkt.pos;

                if (management && (pkt.size != management->GetDataSize() ||
                                   memcmp(pkt.data, management->GetData(), pkt.size)))
                {
                    statement.reset();
                    resolved = true;
                }
                current = info;
                management = copyPacket(pkt, target);
            }
            else if (management && (info.text || info.clear))
            {
                resolved = true;
                unknown = false;
                const int64_t elapsed = -delta / 90; // 90 kHz ticks to milliseconds
                const int64_t remaining = info.durationMs - elapsed;
                if (info.durationMs >= 0 && remaining <= 0)
                {
                    statement.reset();
                    continue;
                }
                // One DirectShow tick separates management and statement at segment start.
                statement = copyPacket(pkt, target + 1);
                if (!statement || (info.durationMs >= 0 && elapsed > 0 &&
                    !ARIB::RetargetTime(statement->GetData(), statement->GetDataSize(), remaining)))
                {
                    reached = false;
                    break;
                }
            }
        }
        av_packet_unref(&pkt);
        if (!reached || unknown || CaptionProbe::Interrupted(&probe))
            return;

        if (management && (resolved || start == 0 || window == maxWindow))
        {
            if (statement)
                m_aribPreroll.push_front(std::move(statement));
            m_aribPreroll.push_front(std::move(management));
            if (resolved)
                m_aribPrerollEndPos = std::max<int64_t>(m_aribPrerollEndPos, lastPos);
            return;
        }
        if (!start)
            break;
        anchor = firstManagement;
        tailManagement = std::move(management);
    }
}
