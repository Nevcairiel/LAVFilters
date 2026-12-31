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

void CLAVFDemuxer::ProbeARIB(AVStream *stream)
{
    if (!m_bMPEGTS || !m_bFileInput || m_pBluRay || !m_avFormat->pb ||
        !(m_avFormat->pb->seekable & AVIO_SEEKABLE_NORMAL) || (m_avFormat->flags & AVFMT_FLAG_NETWORK) ||
        !IsLocalFile(m_avFormat->url))
        return;

    CaptionProbe probe(m_avFormat->interrupt_callback, true);
    if (!probe.Open(m_avFormat->url, stream->id))
        return;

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
}
