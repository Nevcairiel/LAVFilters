/*
 *      Copyright (C) 2026 Hendrik Leppkes
 *      http://www.1f0.de
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include "stdafx.h"
#include "nvdec.h"

#include "IMediaSideData.h"

#include <emmintrin.h>

extern "C"
{
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"

// the loader has to come before hwcontext_cuda.h, which looks for the CUDA SDK otherwise
#define FFNV_LOG_FUNC(logctx, msg, ...)
#define FFNV_DEBUG_LOG_FUNC(logctx, msg, ...)
// only load the driver from the system directory
#define FFNV_LOAD_FUNC(path) LoadLibraryExA(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)
#define FFNV_SYM_FUNC(lib, sym) GetProcAddress((lib), (sym))
#define FFNV_FREE_FUNC(lib) FreeLibrary(lib)
// its TIMECODE type conflicts with the DirectShow one
#define TIMECODE CUVIDTIMECODE
#include "ffnvcodec/dynlink_loader.h"
#undef TIMECODE

#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_cuda.h"
}

////////////////////////////////////////////////////////////////////////////////
// Constructor
////////////////////////////////////////////////////////////////////////////////

ILAVDecoder *CreateDecoderNVDEC()
{
    return new CDecNVDEC();
}

////////////////////////////////////////////////////////////////////////////////
// Pixel format conversion
////////////////////////////////////////////////////////////////////////////////

// Split interleaved 8-bit chroma into two planes. width is in pairs
static void SplitChroma8(BYTE *pDstU, BYTE *pDstV, ptrdiff_t dstStride, const BYTE *pSrc, ptrdiff_t srcStride, int width,
                         int height)
{
    const __m128i mask = _mm_set1_epi16(0xFF);
    for (int y = 0; y < height; y++)
    {
        const BYTE *src = pSrc + y * srcStride;
        BYTE *dstU = pDstU + y * dstStride;
        BYTE *dstV = pDstV + y * dstStride;

        int x = 0;
        for (; x + 16 <= width; x += 16)
        {
            __m128i a = _mm_loadu_si128((const __m128i *)(src + 2 * x));
            __m128i b = _mm_loadu_si128((const __m128i *)(src + 2 * x + 16));
            __m128i u = _mm_packus_epi16(_mm_and_si128(a, mask), _mm_and_si128(b, mask));
            __m128i v = _mm_packus_epi16(_mm_srli_epi16(a, 8), _mm_srli_epi16(b, 8));
            _mm_storeu_si128((__m128i *)(dstU + x), u);
            _mm_storeu_si128((__m128i *)(dstV + x), v);
        }
        for (; x < width; x++)
        {
            dstU[x] = src[2 * x];
            dstV[x] = src[2 * x + 1];
        }
    }
}

// Convert 8-bit 4:2:2 from interleaved to planar chroma, the only NVDEC format that is not supported directly.
// swscale can do this as well, but is several times slower.
static HRESULT ConvertFromNVDEC(const AVFrame *pSrc, LAVFrame *pDst)
{
    if (pSrc->format != AV_PIX_FMT_NV16)
    {
        ASSERT(0);
        return E_UNEXPECTED;
    }

    const int width = pSrc->width;
    const int height = pSrc->height;
    ASSERT(pDst->width == width && pDst->height == height);
    ASSERT(pDst->format == LAVPixFmt_YUV422 && pDst->bpp == 8);

    for (int y = 0; y < height; y++)
        memcpy(pDst->data[0] + y * pDst->stride[0], pSrc->data[0] + y * (ptrdiff_t)pSrc->linesize[0], width);

    SplitChroma8(pDst->data[1], pDst->data[2], pDst->stride[1], pSrc->data[1], pSrc->linesize[1], (width + 1) / 2,
                 height);
    return S_OK;
}

////////////////////////////////////////////////////////////////////////////////
// NVDEC decoder implementation
////////////////////////////////////////////////////////////////////////////////

// Longest time between two pictures that is not considered a gap in the stream
#define NVDEC_MAX_FRAME_DIFF REF_SECOND_MULT

// Codecs that can be interlaced, and are decoded with hardware deinterlacing
static bool IsDeintCodec(AVCodecID codec)
{
    return codec == AV_CODEC_ID_H264 || codec == AV_CODEC_ID_MPEG2VIDEO || codec == AV_CODEC_ID_MPEG1VIDEO ||
           codec == AV_CODEC_ID_VC1 || codec == AV_CODEC_ID_WMV3 || codec == AV_CODEC_ID_MPEG4;
}

CDecNVDEC::CDecNVDEC(void)
    : CDecAvcodec()
{
}

CDecNVDEC::~CDecNVDEC(void)
{
    ReleaseFrame(&m_pHeldFrame);
    DestroyDecoder();
    av_buffer_unref(&m_pDevCtx);
    cuda_free_functions(&m_pCuda);
}

// ILAVDecoder
STDMETHODIMP CDecNVDEC::Init()
{
    HRESULT hr = CDecAvcodec::Init();
    if (FAILED(hr))
        return hr;

    if (cuda_load_functions(&m_pCuda, nullptr) < 0)
    {
        DbgLog((LOG_TRACE, 10, L"CDecNVDEC::Init(): CUDA is not available"));
        return E_FAIL;
    }

    DWORD dwDevice = m_pCallback->GetGPUDeviceIndex();
    if (dwDevice != DWORD_MAX)
    {
        char device[16];
        sprintf_s(device, "%lu", dwDevice);
        if (av_hwdevice_ctx_create(&m_pDevCtx, AV_HWDEVICE_TYPE_CUDA, device, nullptr, 0) >= 0)
        {
            m_nDevice = (int)dwDevice;
            return S_OK;
        }
        DbgLog((LOG_TRACE, 10, L"CDecNVDEC::Init(): Device %lu is not usable, trying the default device", dwDevice));
    }

    // CUDA orders the devices fastest first
    if (av_hwdevice_ctx_create(&m_pDevCtx, AV_HWDEVICE_TYPE_CUDA, "0", nullptr, 0) < 0)
    {
        DbgLog((LOG_TRACE, 10, L"CDecNVDEC::Init(): No usable CUDA device"));
        return E_FAIL;
    }
    m_nDevice = 0;

    return S_OK;
}

STDMETHODIMP CDecNVDEC::InitDecoder(AVCodecID codec, const CMediaType *pmt, const MediaSideDataFFMpeg *pSideData)
{
    DbgLog((LOG_TRACE, 10, L"CDecNVDEC::InitDecoder(): Initializing NVDEC decoder"));

    ReleaseFrame(&m_pHeldFrame);
    m_rtLastDiff = AV_NOPTS_VALUE;

    m_bFailHWDecode = FALSE;
    m_bDeintAvailable = IsDeintCodec(codec);

    HRESULT hr = CDecAvcodec::InitDecoder(codec, pmt, pSideData);
    if (FAILED(hr))
        return hr;

    // Some codecs already pick the pixel format when they are opened
    if (m_bFailHWDecode)
        return E_FAIL;

    return S_OK;
}

HRESULT CDecNVDEC::AdditionaDecoderInit()
{
    m_pAVCtx->hw_device_ctx = av_buffer_ref(m_pDevCtx);
    if (m_pAVCtx->hw_device_ctx == nullptr)
        return E_OUTOFMEMORY;

    m_pAVCtx->thread_count = 1;
    m_pAVCtx->thread_type = 0;
    m_pAVCtx->opaque = this;
    m_pAVCtx->get_format = get_nvdec_format;
    m_pAVCtx->get_buffer2 = get_nvdec_buffer;
    m_pAVCtx->extra_hw_frames = NVDEC_EXTRA_SURFACES;

    // disable error concealment in hwaccel mode, it doesn't work either way
    m_pAVCtx->error_concealment = 0;
    av_opt_set_int(m_pAVCtx, "enable_er", 0, AV_OPT_SEARCH_CHILDREN);

    return S_OK;
}

HRESULT CDecNVDEC::PostDecode()
{
    if (m_bFailHWDecode)
    {
        DbgLog((LOG_TRACE, 10, L"CDecNVDEC::PostDecode(): HW decoder failed, falling back to software decoding"));
        DeliverHeldPicture(AV_NOPTS_VALUE);
        return E_FAIL;
    }
    return S_OK;
}

enum AVPixelFormat CDecNVDEC::get_nvdec_format(struct AVCodecContext *s, const enum AVPixelFormat *pix_fmts)
{
    CDecNVDEC *pDec = (CDecNVDEC *)s->opaque;

    const enum AVPixelFormat *p;
    for (p = pix_fmts; *p != AV_PIX_FMT_NONE; p++)
    {
        if (*p == AV_PIX_FMT_CUDA)
        {
            // Always request it if the codec can be interlaced, the settings can change at any time
            if (IsDeintCodec(s->codec_id))
                s->hwaccel_flags |= AV_HWACCEL_FLAG_NVDEC_DEINTERLACE;
            else
                s->hwaccel_flags &= ~AV_HWACCEL_FLAG_NVDEC_DEINTERLACE;
            return *p;
        }
    }

    // Not offered for formats the hwaccel doesn't know, or not offered again if it failed to initialize
    pDec->m_bFailHWDecode = TRUE;

    for (p = pix_fmts; *p != AV_PIX_FMT_NONE; p++)
    {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(*p);
        if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
            break;
    }
    return *p;
}

CDecNVDEC::NVDECPictureInfo CDecNVDEC::GetCurrentPictureInfo()
{
    NVDECPictureInfo info = {m_pAVCtx->progressive_sequence, 0};

    // MPEG-4 streams only specify the resolution of the timestamps
    if (m_nCodecId != AV_CODEC_ID_MPEG4)
        info.rtFrameDuration = GetFrameDuration();

    if (info.rtFrameDuration == 0)
    {
        const CMediaType &mt = m_pCallback->GetInputMediaType();
        videoFormatTypeHandler(mt.Format(), mt.FormatType(), nullptr, &info.rtFrameDuration);
    }

    return info;
}

int CDecNVDEC::get_nvdec_buffer(struct AVCodecContext *c, AVFrame *pic, int flags)
{
    CDecNVDEC *pDec = (CDecNVDEC *)c->opaque;

    int ret = avcodec_default_get_buffer2(c, pic, flags);
    if (ret < 0)
        return ret;

    av_buffer_unref(&pic->opaque_ref);
    pic->opaque_ref = av_buffer_alloc(sizeof(NVDECPictureInfo));
    if (pic->opaque_ref)
        *(NVDECPictureInfo *)pic->opaque_ref->data = pDec->GetCurrentPictureInfo();

    return ret;
}

STDMETHODIMP CDecNVDEC::Flush()
{
    ReleaseFrame(&m_pHeldFrame);
    m_rtLastDiff = AV_NOPTS_VALUE;

    return CDecAvcodec::Flush();
}

STDMETHODIMP CDecNVDEC::EndOfStream()
{
    CDecAvcodec::EndOfStream();
    DeliverHeldPicture(AV_NOPTS_VALUE);

    return S_OK;
}

STDMETHODIMP_(BOOL) CDecNVDEC::IsInterlaced(BOOL bAllowGuess)
{
    if (m_bDeintAvailable && m_pSettings->GetHWAccelDeintMode() != HWDeintMode_Weave &&
        m_pSettings->GetDeinterlacingMode() != DeintMode_Disable)
        return FALSE;

    return CDecAvcodec::IsInterlaced(bAllowGuess);
}

HRESULT CDecNVDEC::HandleDXVA2Frame(LAVFrame *pFrame)
{
    if (pFrame->flags & LAV_FRAME_FLAG_FLUSH)
    {
        DeliverHeldPicture(AV_NOPTS_VALUE);
        return Deliver(pFrame);
    }

    ASSERT(pFrame->format == LAVPixFmt_CUDA);

    DeliverHeldPicture(pFrame->rtStart);

    const AVFrame *pHWFrame = (const AVFrame *)pFrame->priv_data;
    const NVDECPictureInfo info =
        pHWFrame->opaque_ref ? *(const NVDECPictureInfo *)pHWFrame->opaque_ref->data : GetCurrentPictureInfo();

    m_pHeldFrame = pFrame;
    m_HeldDeint = Deint_None;

    if (IsDeintCodec(m_nCodecId))
    {
        // Frames are already mapped if the driver doesn't support deinterlacing them
        m_bDeintAvailable = (pHWFrame->data[0] == nullptr);
        if (m_bDeintAvailable)
        {
            m_HeldDeint = DecideDeinterlacing(pFrame, info.bProgressiveSequence);
            SetDeinterlacedFlags(pFrame, m_HeldDeint);
        }

        if (info.rtFrameDuration > 0)
        {
            if (m_HeldDeint == Deint_Fields)
                pFrame->avgFrameDuration = info.rtFrameDuration / 2;
            else if (m_iInterlaced == 1)
                pFrame->avgFrameDuration = info.rtFrameDuration;
        }
    }

    if (pFrame->flags & LAV_FRAME_FLAG_END_OF_SEQUENCE)
        DeliverHeldPicture(AV_NOPTS_VALUE);

    return S_OK;
}

CDecNVDEC::DeintProcessing CDecNVDEC::DecideDeinterlacing(const LAVFrame *pFrame, BOOL bProgressiveSequence)
{
    const LAVDeintMode mode = m_pSettings->GetDeinterlacingMode();

    if (m_pSettings->GetHWAccelDeintMode() == HWDeintMode_Weave || mode == DeintMode_Disable)
        return Deint_None;

    // Pictures in soft telecine are complete film frames, even those flagged as interlaced. Broadcasts often only mark
    // the pictures with a repeated field as progressive. Deinterlacing would only cost detail.
    if (m_nSoftTelecine > 0)
        return Deint_Film;

    // Leave progressive sequences to the renderer, even if a picture is flagged as interlaced
    if (bProgressiveSequence && mode != DeintMode_Force)
        return Deint_Progressive;

    // The aggressive and force modes are already part of this flag
    if (!pFrame->interlaced)
        return Deint_Progressive;

    return (m_pSettings->GetHWAccelDeintOutput() == DeintOutput_FramePerField) ? Deint_Fields : Deint_Frame;
}

void CDecNVDEC::SetDeinterlacedFlags(LAVFrame *pFrame, DeintProcessing deint)
{
    if (deint == Deint_Film || deint == Deint_Frame || deint == Deint_Fields)
        pFrame->interlaced = 0;

    if (deint == Deint_Fields)
        pFrame->repeat = 0;
}

HRESULT CDecNVDEC::DeliverHeldPicture(REFERENCE_TIME rtNext)
{
    if (m_pHeldFrame == nullptr)
        return S_FALSE;

    LAVFrame *pFrames[2] = {m_pHeldFrame, nullptr};
    m_pHeldFrame = nullptr;

    AVFrame *pHWFrame = (AVFrame *)pFrames[0]->priv_data;
    pFrames[0]->priv_data = nullptr;
    pFrames[0]->destruct = nullptr;

    // Without a stop time, a default based on the frame rate is used when the frame is delivered
    pFrames[0]->rtStop = AV_NOPTS_VALUE;

    const BOOL bFields = (m_HeldDeint == Deint_Fields);
    REFERENCE_TIME rtSecond = AV_NOPTS_VALUE, rtStop = AV_NOPTS_VALUE;
    const REFERENCE_TIME rtStart = pFrames[0]->rtStart;
    if (rtStart != AV_NOPTS_VALUE)
    {
        // Ignore jumps in either direction, and continue with the last difference
        if (rtNext != AV_NOPTS_VALUE && rtNext > rtStart && rtNext - rtStart <= NVDEC_MAX_FRAME_DIFF)
            m_rtLastDiff = rtNext - rtStart;

        REFERENCE_TIME rtDiff = m_rtLastDiff;
        if (rtDiff == AV_NOPTS_VALUE && bFields && pFrames[0]->avgFrameDuration > 0)
            rtDiff = pFrames[0]->avgFrameDuration * 2;

        if (rtDiff != AV_NOPTS_VALUE)
        {
            rtSecond = rtStart + rtDiff / 2;
            rtStop = rtStart + rtDiff;
            pFrames[0]->rtStop = bFields ? rtSecond : rtStop;
        }
    }

    // This has to happen first, the frame is gone once it was delivered
    if (bFields && SUCCEEDED(CreateSecondField(pFrames[0], &pFrames[1])))
    {
        pFrames[0]->flags &= ~LAV_FRAME_FLAG_END_OF_SEQUENCE;
        pFrames[1]->rtStart = rtSecond;
        pFrames[1]->rtStop = rtStop;
    }

    const BOOL bProgressive = (m_HeldDeint != Deint_Frame && m_HeldDeint != Deint_Fields);
    const BOOL bTFF = pFrames[0]->tff;
    HRESULT hr = S_OK;
    for (int i = 0; i < 2 && pFrames[i]; i++)
    {
        AVFrame *pSW = nullptr;
        hr = ReadbackFrame(pHWFrame, bProgressive, bTFF, i == 1, &pSW);
        if (SUCCEEDED(hr))
            hr = DeliverReadback(pFrames[i], pSW);
        else
            ReleaseFrame(&pFrames[i]);
    }

    av_frame_free(&pHWFrame);
    return hr;
}

HRESULT CDecNVDEC::CreateSecondField(const LAVFrame *pFrame, LAVFrame **ppSecond)
{
    LAVFrame *pSecond = nullptr;
    HRESULT hr = AllocateFrame(&pSecond);
    if (FAILED(hr))
        return hr;

    // The frame doesn't own any buffers at this point
    ASSERT(pFrame->priv_data == nullptr && pFrame->destruct == nullptr);

    *pSecond = *pFrame;
    pSecond->side_data = nullptr;
    pSecond->side_data_count = 0;
    for (int i = 0; i < pFrame->side_data_count; i++)
    {
        // Captions would be shown twice
        if (pFrame->side_data[i].guidType == IID_MediaSideDataEIA608CC)
            continue;

        BYTE *p = AddLAVFrameSideData(pSecond, pFrame->side_data[i].guidType, pFrame->side_data[i].size);
        if (p)
            memcpy(p, pFrame->side_data[i].data, pFrame->side_data[i].size);
    }

    *ppSecond = pSecond;
    return S_OK;
}

HRESULT CDecNVDEC::ReadbackFrame(const AVFrame *pSrc, BOOL bProgressive, BOOL bTFF, BOOL bSecondField, AVFrame **ppDst)
{
    AVFrame *pMapped = nullptr;
    AVFrame *pDst = av_frame_alloc();
    if (pDst == nullptr)
        return E_OUTOFMEMORY;

    int ret = 0;
    if (pSrc->data[0] == nullptr)
    {
        pMapped = av_frame_alloc();
        if (pMapped == nullptr)
            ret = AVERROR(ENOMEM);

        // The deinterlacer is one field behind, and the first progressive picture after it still returns its last
        // field. Mapping the picture twice avoids losing it.
        if (ret >= 0 && bProgressive && m_bLastMapInterlaced)
        {
            ret = av_nvdec_map_frame(pMapped, pSrc, bProgressive, bTFF, bSecondField);
            av_frame_unref(pMapped);
        }

        if (ret >= 0)
            ret = av_nvdec_map_frame(pMapped, pSrc, bProgressive, bTFF, bSecondField);

        if (ret >= 0)
            m_bLastMapInterlaced = !bProgressive;
    }

    // Without a buffer in the destination, ffmpeg uses its own pool of pinned memory, which is several times faster
    if (ret >= 0)
        ret = av_hwframe_transfer_data(pDst, pMapped ? pMapped : pSrc, 0);

    av_frame_free(&pMapped);

    if (ret < 0)
    {
        DbgLog((LOG_ERROR, 10, L"CDecNVDEC::ReadbackFrame(): Reading back the frame failed (%d)", ret));
        av_frame_free(&pDst);
        return E_FAIL;
    }

    *ppDst = pDst;
    return S_OK;
}

HRESULT CDecNVDEC::DeliverReadback(LAVFrame *pFrame, AVFrame *pSW)
{
    // The codec context may already describe the next stream, so only use the format of the frame itself
    AVPixelFormatMapping map = getFFToLAVPixFmtMapping((AVPixelFormat)pSW->format);
    pFrame->format = map.lavpixfmt;
    pFrame->sw_format = map.lavpixfmt;
    pFrame->bpp = map.bpp;

    if (map.conversion)
    {
        HRESULT hr = AllocLAVFrameBuffers(pFrame);
        if (SUCCEEDED(hr))
            hr = ConvertFromNVDEC(pSW, pFrame);

        av_frame_free(&pSW);
        if (FAILED(hr))
        {
            DbgLog((LOG_ERROR, 10, L"CDecNVDEC::DeliverReadback(): Converting the frame failed (0x%x)", hr));
            ReleaseFrame(&pFrame);
            return hr;
        }
    }
    else
    {
        for (int i = 0; i < 4; i++)
        {
            pFrame->data[i] = pSW->data[i];
            pFrame->stride[i] = pSW->linesize[i];
        }

        pFrame->priv_data = pSW;
        pFrame->destruct = lav_avframe_free;
        pFrame->flags |= LAV_FRAME_FLAG_BUFFER_MODIFY;
    }

    return Deliver(pFrame);
}

STDMETHODIMP CDecNVDEC::GetPixelFormat(LAVPixelFormat *pPix, int *pBpp, LAVPixelFormat *pPixSoftware)
{
    // Called before the first picture is decoded, so this has to be based on the format of the codec
    LAVPixelFormat pix;
    int bpp = 8;

    switch (m_pAVCtx ? m_pAVCtx->sw_pix_fmt : AV_PIX_FMT_NONE)
    {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_GRAY8: pix = LAVPixFmt_NV12; break;
    case AV_PIX_FMT_YUV420P10:
    case AV_PIX_FMT_GRAY10:
        pix = LAVPixFmt_P016;
        bpp = 10;
        break;
    case AV_PIX_FMT_YUV420P12:
        pix = LAVPixFmt_P016;
        bpp = 12;
        break;
    case AV_PIX_FMT_YUV422P:
    case AV_PIX_FMT_YUVJ422P: pix = LAVPixFmt_YUV422; break;
    case AV_PIX_FMT_YUV422P10:
        pix = LAVPixFmt_P216;
        bpp = 10;
        break;
    case AV_PIX_FMT_YUV422P12:
        pix = LAVPixFmt_P216;
        bpp = 12;
        break;
    case AV_PIX_FMT_YUV444P:
    case AV_PIX_FMT_YUVJ444P: pix = LAVPixFmt_YUV444; break;
    case AV_PIX_FMT_YUV444P10:
        pix = LAVPixFmt_YUV444bXMSB;
        bpp = 10;
        break;
    case AV_PIX_FMT_YUV444P12:
        pix = LAVPixFmt_YUV444bXMSB;
        bpp = 12;
        break;
    // Not known yet, or not supported by NVDEC, which is only noticed when decoding starts
    default: pix = LAVPixFmt_NV12; break;
    }

    // Output is always in system memory
    if (pPix)
        *pPix = pix;
    if (pBpp)
        *pBpp = bpp;
    if (pPixSoftware)
        *pPixSoftware = pix;
    return S_OK;
}

STDMETHODIMP CDecNVDEC::GetHWAccelActiveDevice(BSTR *pstrDeviceName)
{
    CheckPointer(pstrDeviceName, E_POINTER);

    if (m_pDevCtx == nullptr)
        return E_UNEXPECTED;

    CUdevice device;
    char name[256] = {0};
    if (m_pCuda->cuDeviceGet(&device, m_nDevice) != CUDA_SUCCESS ||
        m_pCuda->cuDeviceGetName(name, countof(name), device) != CUDA_SUCCESS)
        return E_UNEXPECTED;

    *pstrDeviceName = SysAllocString(CA2W(name));
    return S_OK;
}
