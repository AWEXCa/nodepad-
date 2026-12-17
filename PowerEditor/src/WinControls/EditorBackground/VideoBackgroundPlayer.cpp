// This file is part of Notepad++ project
// Copyright (C)2024 Notepad++ contributors

// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License
// as published by the Free Software Foundation; either
// version 2 of the License, or (at your option) any later version.
//
// Note that the GNU General Public License does not permit
// incorporating this program into proprietary programs

#include "VideoBackgroundPlayer.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <algorithm>

#include "EditorBackground.h"

namespace
{
	constexpr unsigned int ebMinFrameIntervalMs = 16;  // don't exceed ~60 fps
	constexpr unsigned int ebMaxFrameIntervalMs = 200; // don't go below ~5 fps
	constexpr unsigned int ebIdleIntervalMs = 100;
}

VideoBackgroundPlayer::~VideoBackgroundPlayer()
{
	close();
}

void VideoBackgroundPlayer::open(const wchar_t* filePath, unsigned int fps, LONG heightCap)
{
	_filePath = filePath;
	_fps = std::clamp(fps, 5u, 60u);
	_heightCap = heightCap;
	_running = true;
	_thread = std::make_unique<std::thread>(&VideoBackgroundPlayer::decodeLoop, this);
}

void VideoBackgroundPlayer::close()
{
	if (_thread)
	{
		_running = false;
		if (_thread->joinable())
		{
			_thread->join();
		}
		_thread.reset();
	}
}

void VideoBackgroundPlayer::decodeLoop()
{
	auto& mgr = EditorBackgroundMgr::getInstance();

	HRESULT hrInit = ::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
	if (FAILED(hrInit))
	{
		mgr.onVideoFailed();
		return;
	}

	bool failed = false;

	IMFSourceReader* pReader = nullptr;
	IMFAttributes* pReaderAttrs = nullptr;
	IMFMediaType* pOutputType = nullptr;
	IMFMediaType* pCurrentType = nullptr;

	do
	{
		// Enable advanced video processing so the Source Reader inserts its
		// color converter / video rescaler when delivering RGB32 output.
		// Without this flag, SetCurrentMediaType(RGB32) fails on systems where
		// the standalone color converter MFT is not registered.
		HRESULT hrAttr = ::MFCreateAttributes(&pReaderAttrs, 1);
		if (SUCCEEDED(hrAttr))
		{
			hrAttr = pReaderAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
		}
		if (FAILED(hrAttr))
		{
			failed = true;
			break;
		}

		HRESULT hr = ::MFCreateSourceReaderFromURL(_filePath.c_str(), pReaderAttrs, &pReader);
		if (FAILED(hr) || !pReader)
		{
			failed = true;
			break;
		}

		// audio is not needed for a background video
		pReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
		pReader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

		// query the native video size
		UINT32 nativeW = 0;
		UINT32 nativeH = 0;
		{
			IMFMediaType* pNativeType = nullptr;
			HRESULT hrNative = pReader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &pNativeType);
			if (SUCCEEDED(hrNative))
			{
				hrNative = ::MFGetAttributeSize(pNativeType, MF_MT_FRAME_SIZE, &nativeW, &nativeH);
				pNativeType->Release();
			}
			if (FAILED(hrNative) || !nativeW || !nativeH)
			{
				failed = true;
				break;
			}
		}

		// allocate the shared frame (the manager caps the size to bound memory usage)
		LONG frameW = 0;
		LONG frameH = 0;
		mgr.resizeFrame(static_cast<LONG>(nativeW), static_cast<LONG>(nativeH), _heightCap, &frameW, &frameH);

		// ask the source reader for RGB32 output at the frame size
		HRESULT hrOut = ::MFCreateMediaType(&pOutputType);
		if (SUCCEEDED(hrOut))
		{
			hrOut = pOutputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		}
		if (SUCCEEDED(hrOut))
		{
			hrOut = pOutputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
		}
		if (SUCCEEDED(hrOut))
		{
			hrOut = ::MFSetAttributeSize(pOutputType, MF_MT_FRAME_SIZE, static_cast<UINT32>(frameW), static_cast<UINT32>(frameH));
		}
		if (SUCCEEDED(hrOut))
		{
			hrOut = pReader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, pOutputType);
		}
		if (FAILED(hrOut))
		{
			failed = true;
			break;
		}

		// query the actual output type (the source reader may have adjusted the requested size)
		LONG actualW = frameW;
		LONG actualH = frameH;
		LONG strideAbs = actualW * 4;
		bool bottomUp = false; // RGB32 output without explicit stride is top-down

		HRESULT hrCur = pReader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &pCurrentType);
		if (FAILED(hrCur))
		{
			failed = true;
		}
		if (SUCCEEDED(hrCur))
		{
			UINT32 outW = 0;
			UINT32 outH = 0;
			if (SUCCEEDED(::MFGetAttributeSize(pCurrentType, MF_MT_FRAME_SIZE, &outW, &outH)) && outW && outH)
			{
				actualW = static_cast<LONG>(outW);
				actualH = static_cast<LONG>(outH);
				if (actualW != frameW || actualH != frameH)
				{
					mgr.resizeFrame(actualW, actualH, _heightCap, &frameW, &frameH);
				}
			}

			UINT32 strideValue = 0;
			if (pCurrentType->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideValue) == S_OK)
			{
				const LONG stride = static_cast<LONG>(strideValue);
				if (stride < 0)
				{
					strideAbs = -stride;
					bottomUp = true;
				}
				else if (stride > 0)
				{
					strideAbs = stride;
					bottomUp = false;
				}
			}

			UINT32 frameRateNum = 0;
			UINT32 frameRateDen = 0;
			unsigned int frameIntervalMs = 1000 / _fps;
			if (SUCCEEDED(::MFGetAttributeRatio(pCurrentType, MF_MT_FRAME_RATE, &frameRateNum, &frameRateDen)) && frameRateNum && frameRateDen)
			{
				// never deliver frames faster than the video's own frame rate
				const double nativeInterval = 1000.0 * frameRateDen / frameRateNum;
				frameIntervalMs = std::max(frameIntervalMs, static_cast<unsigned int>(nativeInterval));
			}
			frameIntervalMs = std::clamp(frameIntervalMs, ebMinFrameIntervalMs, ebMaxFrameIntervalMs);
			pCurrentType->Release();
			pCurrentType = nullptr;

			// decoding loop
			PROPVARIANT startPosition{};
			startPosition.vt = VT_I8;
			startPosition.hVal.QuadPart = 0;

			while (_running)
			{
				if (!mgr.isAnyViewVisible())
				{
					::Sleep(ebIdleIntervalMs); // don't burn CPU while nothing can be seen
					continue;
				}

				DWORD flags = 0;
				IMFSample* pSample = nullptr;
				HRESULT hr = pReader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, nullptr, &pSample);

				if (FAILED(hr))
				{
					failed = true;
					break;
				}

				if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
				{
					if (pSample)
					{
						pSample->Release();
						pSample = nullptr;
					}

					// loop the video
					if (FAILED(pReader->SetCurrentPosition(GUID_NULL, startPosition)))
					{
						failed = true;
						break;
					}
					continue;
				}

				if (pSample)
				{
					IMFMediaBuffer* pBuffer = nullptr;
					if (SUCCEEDED(pSample->ConvertToContiguousBuffer(&pBuffer)))
					{
						BYTE* pData = nullptr;
						DWORD dataLen = 0;
						if (SUCCEEDED(pBuffer->Lock(&pData, nullptr, &dataLen)))
						{
							mgr.setFramePixels(pData, strideAbs, actualW, actualH, bottomUp);
							pBuffer->Unlock();
							mgr.notifyFrameReady();
						}
						pBuffer->Release();
					}
					pSample->Release();
					pSample = nullptr;
				}

				::Sleep(frameIntervalMs);
			}
		}
	} while (false);

	if (pCurrentType)
	{
		pCurrentType->Release();
	}
	if (pOutputType)
	{
		pOutputType->Release();
	}
	if (pReaderAttrs)
	{
		pReaderAttrs->Release();
	}
	if (pReader)
	{
		pReader->Release();
	}

	::MFShutdown();

	if (failed && _running)
	{
		mgr.onVideoFailed();
	}
}
