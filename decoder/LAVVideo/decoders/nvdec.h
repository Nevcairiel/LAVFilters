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

#pragma once

#include "avcodec.h"

struct CudaFunctions;

// Decoder surfaces needed in addition to those of the codec itself, for example for the held picture
#define NVDEC_EXTRA_SURFACES 4

class CDecNVDEC : public CDecAvcodec
{
  public:
    CDecNVDEC(void);
    virtual ~CDecNVDEC(void);

    // ILAVDecoder
    STDMETHODIMP InitDecoder(AVCodecID codec, const CMediaType *pmt, const MediaSideDataFFMpeg *pSideData);
    STDMETHODIMP Flush();
    STDMETHODIMP EndOfStream();
    STDMETHODIMP_(BOOL) IsInterlaced(BOOL bAllowGuess);
    STDMETHODIMP GetPixelFormat(LAVPixelFormat *pPix, int *pBpp, LAVPixelFormat *pPixSoftware);
    STDMETHODIMP_(const WCHAR *) GetDecoderName() { return L"nvdec"; }
    STDMETHODIMP GetHWAccelActiveDevice(BSTR *pstrDeviceName);

    // CDecBase
    STDMETHODIMP Init();

  protected:
    HRESULT AdditionaDecoderInit();
    HRESULT PostDecode();
    HRESULT HandleDXVA2Frame(LAVFrame *pFrame);
    BOOL IsHardwareAccelerator() { return TRUE; }

  private:
    // Stream properties when a picture was decoded, stored in AVFrame::opaque_ref.
    // Pictures are output later, when the codec context may already describe the next stream.
    struct NVDECPictureInfo
    {
        BOOL bProgressiveSequence;
        REFERENCE_TIME rtFrameDuration;
    };

    enum DeintProcessing
    {
        Deint_None,        // not processed, flags unchanged
        Deint_Progressive, // processed as progressive, flags unchanged
        Deint_Film,        // soft telecine: processed as progressive, and marked as such
        Deint_Frame,       // deinterlaced, one output
        Deint_Fields,      // deinterlaced, one output per field
    };

    static enum AVPixelFormat get_nvdec_format(struct AVCodecContext *s, const enum AVPixelFormat *pix_fmts);
    static int get_nvdec_buffer(struct AVCodecContext *c, AVFrame *pic, int flags);

    NVDECPictureInfo GetCurrentPictureInfo();

    // Decide how the hardware deinterlacer handles a picture. Call it when the picture arrives from the decoder
    DeintProcessing DecideDeinterlacing(const LAVFrame *pFrame, BOOL bProgressiveSequence);

    // Set the flags of a frame for the output of the deinterlacer
    static void SetDeinterlacedFlags(LAVFrame *pFrame, DeintProcessing deint);

    // Deliver the held picture, if any. rtNext is the start time of the following picture
    HRESULT DeliverHeldPicture(REFERENCE_TIME rtNext);

    // Create the frame for the second field, with the properties of the first
    HRESULT CreateSecondField(const LAVFrame *pFrame, LAVFrame **ppSecond);

    // Read a CUDA frame back into system memory, and deinterlace it, if it's not mapped yet
    HRESULT ReadbackFrame(const AVFrame *pSrc, BOOL bProgressive, BOOL bTFF, BOOL bSecondField, AVFrame **ppDst);

    // Deliver pFrame with the picture in pSW. Takes ownership of both
    HRESULT DeliverReadback(LAVFrame *pFrame, AVFrame *pSW);

  private:
    CudaFunctions *m_pCuda = nullptr;
    AVBufferRef *m_pDevCtx = nullptr;
    int m_nDevice = 0;

    BOOL m_bFailHWDecode = FALSE;
    BOOL m_bDeintAvailable = FALSE;

    // The last picture is held until the start time of the next one is known
    LAVFrame *m_pHeldFrame = nullptr;
    DeintProcessing m_HeldDeint = Deint_None;

    REFERENCE_TIME m_rtLastDiff = AV_NOPTS_VALUE; // time between the last two pictures
    BOOL m_bLastMapInterlaced = FALSE;            // the deinterlacer still holds a field
};
