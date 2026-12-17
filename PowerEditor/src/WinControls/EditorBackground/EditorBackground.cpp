// This file is part of Notepad++ project
// Copyright (C)2024 Notepad++ contributors

// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License
// as published by the Free Software Foundation; either
// version 2 of the License, or (at your option) any later version.
//
// Note that the GNU General Public License does not permit
// incorporating this program into proprietary programs

#include "EditorBackground.h"

#include <commctrl.h>
#include <wincodec.h>

#include <Scintilla.h>

#include <algorithm>

#include "Common.h"
#include "NppConstants.h"
#include "Parameters.h"
#include "dpiManagerV2.h"

namespace
{
	// absolute upper bound of the background frame buffer height, to bound memory usage
	constexpr LONG ebMaxFrameHeight = 4096;

	// scale down the frame proportionally so its height fits into heightCap
	// (heightCap == 0 means "use the native size", still bounded by ebMaxFrameHeight)
	void capFrameSize(LONG& w, LONG& h, LONG heightCap)
	{
		const LONG cap = (heightCap > 0) ? std::min(heightCap, ebMaxFrameHeight) : ebMaxFrameHeight;
		if (h > cap)
		{
			const double scale = static_cast<double>(cap) / h;
			w = std::max<LONG>(1, static_cast<LONG>(w * scale + 0.5));
			h = cap;
		}
	}

	// Technologies whose render target is bound to the screen window, so a
	// WM_PRINTCLIENT into our back buffer would actually paint onto the screen.
	bool ebPaintsDirectlyToScreen(int tech)
	{
		return tech == SC_TECHNOLOGY_DIRECTWRITE || tech == SC_TECHNOLOGY_DIRECTWRITERETAIN || tech == SC_TECHNOLOGY_DIRECT_WRITE_1;
	}

	// Switch the view to SC_TECH_DIRECTWRITEDC (which renders into the DC supplied
	// by WM_PRINTCLIENT) while a background is active, saving the previous value so
	// it can be restored. No-op for GDI/DirectWriteDC which already target the DC.
	void applyTechnologyOverride(HWND hView, EBPaintBuffer* pBuffer)
	{
		if (pBuffer->_savedTechnology != -1)
		{
			return;
		}
		const int current = static_cast<int>(::SendMessage(hView, SCI_GETTECHNOLOGY, 0, 0));
		if (ebPaintsDirectlyToScreen(current))
		{
			::SendMessage(hView, SCI_SETTECHNOLOGY, static_cast<WPARAM>(SC_TECHNOLOGY_DIRECTWRITEDC), 0);
			pBuffer->_savedTechnology = current;
		}
	}

	void restoreTechnologyOverride(HWND hView, EBPaintBuffer* pBuffer)
	{
		if (pBuffer->_savedTechnology != -1)
		{
			::SendMessage(hView, SCI_SETTECHNOLOGY, static_cast<WPARAM>(pBuffer->_savedTechnology), 0);
			pBuffer->_savedTechnology = -1;
		}
	}
}

void EBPaintBuffer::prepare(HDC hOriginalDC, const RECT& clientRc)
{
	if (!_hMemoryDC)
	{
		_hMemoryDC = ::CreateCompatibleDC(hOriginalDC);
	}

	if (!_hBufferBitmap || _size.cx != clientRc.right || _size.cy != clientRc.bottom)
	{
		_size = { clientRc.right, clientRc.bottom };

		if (_hBufferBitmap)
		{
			::SelectObject(_hMemoryDC, _hDefaultBitmap);
			::DeleteObject(_hBufferBitmap);
		}

		_hBufferBitmap = ::CreateCompatibleBitmap(hOriginalDC, _size.cx, _size.cy);
		if (_hBufferBitmap)
		{
			_hDefaultBitmap = static_cast<HBITMAP>(::SelectObject(_hMemoryDC, _hBufferBitmap));
		}
	}
}

void EBPaintBuffer::destroy() noexcept
{
	if (_hBufferBitmap != nullptr)
	{
		::SelectObject(_hMemoryDC, _hDefaultBitmap);
		::DeleteObject(_hBufferBitmap);
		_hBufferBitmap = nullptr;
	}

	if (_hMemoryDC != nullptr)
	{
		::DeleteDC(_hMemoryDC);
		_hMemoryDC = nullptr;
	}

	_size = { 0, 0 };
}

EditorBackgroundMgr& EditorBackgroundMgr::getInstance()
{
	static EditorBackgroundMgr instance;
	return instance;
}

EditorBackgroundMgr::~EditorBackgroundMgr()
{
	stopVideoPlayer();

	std::lock_guard<std::mutex> lock(_frameMutex);
	destroyFrameLocked();
}

void EditorBackgroundMgr::applySettings(EBBgMode mode, const std::wstring& path, unsigned char opacity, unsigned char videoFps, unsigned short videoQuality)
{
	_opacity = opacity;

	if (mode != _mode || path != _path || videoFps != _videoFps || videoQuality != _videoQuality)
	{
		stopVideoPlayer();

		_mode = mode;
		_path = path;
		_videoFps = videoFps;
		_videoQuality = videoQuality;

		{
			std::lock_guard<std::mutex> lock(_frameMutex);
			destroyFrameLocked();
		}

		switch (mode)
		{
			case EBBgMode::image:
			{
				loadImage(path);
				break;
			}

			case EBBgMode::video:
			{
				_videoPlayer = std::make_unique<VideoBackgroundPlayer>();
				_videoPlayer->open(path.c_str(), _videoFps, _videoQuality);
				break;
			}

			default:
			{
				break;
			}
		}
	}

	// With a background active the Scintilla render target must be bound to the DC
	// we supply (SC_TECHNOLOGY_DIRECTWRITEDC), otherwise screen-bound targets
	// (HwndRenderTarget / DXGI swap chain) paint unblended content straight onto
	// the screen during partial repaints. Restore the user technology when the
	// background is turned off.
	applyTechnologyOverrideToAll(_mode != EBBgMode::none);

	redrawViews();
}

void EditorBackgroundMgr::stopVideoPlayer()
{
	if (_videoPlayer)
	{
		_videoPlayer->close();
		_videoPlayer.reset();
	}
}

void EditorBackgroundMgr::redrawViews()
{
	std::vector<std::pair<HWND, EBPaintBuffer*>> views;
	{
		std::lock_guard<std::mutex> lock(_frameMutex);
		views = _views;
	}

	for (auto& view : views)
	{
		::InvalidateRect(view.first, nullptr, FALSE);
	}
}

void EditorBackgroundMgr::applyTechnologyOverrideToAll(bool enable)
{
	std::vector<std::pair<HWND, EBPaintBuffer*>> views;
	{
		std::lock_guard<std::mutex> lock(_frameMutex);
		views = _views;
	}

	for (auto& view : views)
	{
		if (!::IsWindow(view.first))
		{
			continue;
		}
		if (enable)
		{
			applyTechnologyOverride(view.first, view.second);
		}
		else
		{
			restoreTechnologyOverride(view.first, view.second);
		}
	}
}

bool EditorBackgroundMgr::rebuildFrameLocked(LONG width, LONG height)
{
	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = width;
	bmi.bmiHeader.biHeight = -height; // top-down
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	void* bits = nullptr;
	HBITMAP hNewFrame = ::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (!hNewFrame || !bits)
	{
		if (hNewFrame)
		{
			::DeleteObject(hNewFrame);
		}
		return false;
	}

	destroyFrameLocked();

	_hFrame = hNewFrame;
	_frameBits = bits;
	_frameSize = { width, height };

	if (!_hFrameDC)
	{
		_hFrameDC = ::CreateCompatibleDC(nullptr);
	}
	_hFrameDCOldBmp = static_cast<HBITMAP>(::SelectObject(_hFrameDC, _hFrame));

	return true;
}

void EditorBackgroundMgr::destroyFrameLocked()
{
	_frameValid = false;

	if (_hFrameDC && _hFrameDCOldBmp)
	{
		::SelectObject(_hFrameDC, _hFrameDCOldBmp);
		_hFrameDCOldBmp = nullptr;
	}

	if (_hFrame)
	{
		::DeleteObject(_hFrame);
		_hFrame = nullptr;
	}

	_frameBits = nullptr;
	_frameSize = { 0, 0 };
}

void EditorBackgroundMgr::loadImage(const std::wstring& path)
{
	ScopedCOMInit comInit;
	if (!comInit.isInitialized())
	{
		return;
	}

	IWICImagingFactory* pFactory = nullptr;
	IWICBitmapDecoder* pDecoder = nullptr;
	IWICBitmapFrameDecode* pFrame = nullptr;
	IWICFormatConverter* pConverter = nullptr;
	IWICBitmapScaler* pScaler = nullptr;

	HRESULT hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, reinterpret_cast<void**>(&pFactory));
	if (SUCCEEDED(hr))
	{
		hr = pFactory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &pDecoder);
	}
	if (SUCCEEDED(hr))
	{
		hr = pDecoder->GetFrame(0, &pFrame);
	}
	if (SUCCEEDED(hr))
	{
		hr = pFactory->CreateFormatConverter(&pConverter);
	}
	if (SUCCEEDED(hr))
	{
		hr = pConverter->Initialize(pFrame, GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
	}

	UINT srcW = 0;
	UINT srcH = 0;
	if (SUCCEEDED(hr))
	{
		pFrame->GetSize(&srcW, &srcH);
	}

	// copy the whole image scaled down if it is oversized
	LONG frameW = static_cast<LONG>(srcW);
	LONG frameH = static_cast<LONG>(srcH);
	capFrameSize(frameW, frameH, 1920);

	IWICBitmapSource* pSource = pConverter;
	if (SUCCEEDED(hr) && (frameW != static_cast<LONG>(srcW) || frameH != static_cast<LONG>(srcH)))
	{
		hr = pFactory->CreateBitmapScaler(&pScaler);
		if (SUCCEEDED(hr))
		{
			hr = pScaler->Initialize(pConverter, static_cast<UINT>(frameW), static_cast<UINT>(frameH), WICBitmapInterpolationModeFant);
			if (SUCCEEDED(hr))
			{
				pSource = pScaler;
			}
		}
	}

	if (SUCCEEDED(hr))
	{
		std::lock_guard<std::mutex> lock(_frameMutex);
		if (rebuildFrameLocked(frameW, frameH))
		{
			const UINT stride = static_cast<UINT>(frameW) * 4;
			if (SUCCEEDED(pSource->CopyPixels(nullptr, stride, stride * static_cast<UINT>(frameH), static_cast<BYTE*>(_frameBits))))
			{
				_frameValid = true;
			}
		}
	}

	if (pScaler)
	{
		pScaler->Release();
	}
	if (pConverter)
	{
		pConverter->Release();
	}
	if (pFrame)
	{
		pFrame->Release();
	}
	if (pDecoder)
	{
		pDecoder->Release();
	}
	if (pFactory)
	{
		pFactory->Release();
	}
}

bool EditorBackgroundMgr::lockFrame(HBITMAP* hBmp, LONG* width, LONG* height)
{
	_frameMutex.lock();
	if (!_frameValid || !_hFrame)
	{
		_frameMutex.unlock();
		return false;
	}

	*hBmp = _hFrame;
	*width = _frameSize.cx;
	*height = _frameSize.cy;
	return true;
}

void EditorBackgroundMgr::unlockFrame()
{
	_frameMutex.unlock();
}

void EditorBackgroundMgr::subclass(HWND hView)
{
	auto* pBuffer = new EBPaintBuffer;
	if (::SetWindowSubclass(hView, subclassProc, static_cast<UINT_PTR>(SubclassID::editorBackground), reinterpret_cast<DWORD_PTR>(pBuffer)) == TRUE)
	{
		{
			std::lock_guard<std::mutex> lock(_frameMutex);
			if (std::find_if(_views.begin(), _views.end(), [&](const auto& v) { return v.first == hView; }) == _views.end())
			{
				_views.push_back({hView, pBuffer});
			}
		}

		// If a background is already active when this view is created, force
		// DirectWriteDC on it as well so its WM_PRINTCLIENT renders into our buffer.
		if (_mode != EBBgMode::none)
		{
			applyTechnologyOverride(hView, pBuffer);
		}
	}
	else
	{
		delete pBuffer;
	}
}

void EditorBackgroundMgr::unregisterView(HWND hView)
{
	std::lock_guard<std::mutex> lock(_frameMutex);
	std::erase_if(_views, [&](const auto& v) { return v.first == hView; });
}

bool EditorBackgroundMgr::isAnyViewVisible() const
{
	std::lock_guard<std::mutex> lock(_frameMutex);
	for (const auto& view : _views)
	{
		if (::IsWindow(view.first) && ::IsWindowVisible(view.first) && !::IsIconic(view.first))
		{
			return true;
		}
	}
	return false;
}

void EditorBackgroundMgr::resizeFrame(LONG reqW, LONG reqH, LONG heightCap, LONG* outW, LONG* outH)
{
	capFrameSize(reqW, reqH, heightCap);

	std::lock_guard<std::mutex> lock(_frameMutex);
	if (!_hFrame || _frameSize.cx != reqW || _frameSize.cy != reqH)
	{
		rebuildFrameLocked(reqW, reqH); // frame becomes valid once first pixels are copied
	}

	if (outW)
	{
		*outW = reqW;
	}
	if (outH)
	{
		*outH = reqH;
	}
}

void EditorBackgroundMgr::setFramePixels(const void* pixels, LONG srcStrideAbs, LONG srcW, LONG srcH, bool bottomUp)
{
	if (!pixels || srcStrideAbs <= 0 || srcW <= 0 || srcH <= 0)
	{
		return;
	}

	std::lock_guard<std::mutex> lock(_frameMutex);
	if (!_frameBits)
	{
		return;
	}

	const LONG frameW = _frameSize.cx;
	const LONG frameH = _frameSize.cy;
	const LONG copyRows = std::min(srcH, frameH);
	const LONG copyBytesPerRow = std::min(srcW, frameW) * 4;

	const auto* src = static_cast<const BYTE*>(pixels);
	auto* dst = static_cast<BYTE*>(_frameBits);

	for (LONG row = 0; row < copyRows; ++row)
	{
		const LONG dstRow = bottomUp ? (copyRows - 1 - row) : row;
		::memcpy(dst + static_cast<size_t>(dstRow) * frameW * 4, src + static_cast<size_t>(row) * srcStrideAbs, static_cast<size_t>(copyBytesPerRow));
	}

	_frameValid = true;
}

void EditorBackgroundMgr::notifyFrameReady()
{
	std::vector<std::pair<HWND, EBPaintBuffer*>> views;
	{
		std::lock_guard<std::mutex> lock(_frameMutex);
		views = _views;
	}

	for (const auto& view : views)
	{
		::PostMessage(view.first, EB_WM_FRAME, 0, 0);
	}
}

void EditorBackgroundMgr::onVideoFailed()
{
	{
		std::lock_guard<std::mutex> lock(_frameMutex);
		destroyFrameLocked();
	}

	_mode = EBBgMode::none;
	applyTechnologyOverrideToAll(false);
	redrawViews();
}

LRESULT CALLBACK EditorBackgroundMgr::subclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
{
	auto* pBuffer = reinterpret_cast<EBPaintBuffer*>(dwRefData);
	auto& mgr = getInstance();

	switch (uMsg)
	{
		case WM_PAINT:
		{
			// When a background is configured, ALL paints go through our buffer path so
			// the screen can never show unblended (white) editor content, even while the
			// first video frame is still being decoded. Without a background configured,
			// pass through so Scintilla keeps its own optimized painting.
			if (mgr.getMode() != EBBgMode::none)
			{
				return mgr.handlePaint(hWnd, pBuffer);
			}
			break;
		}

		case WM_ERASEBKGND:
		{
			if (!mgr.isActive())
			{
				break;
			}

			if (reinterpret_cast<HDC>(wParam) == pBuffer->_hMemoryDC)
			{
				// erasing the background of our own back buffer is safe
				break;
			}

			// defer erasing into the back buffer during WM_PAINT
			return FALSE;
		}

		case EB_WM_FRAME:
		{
			if (mgr.getMode() != EBBgMode::none)
			{
				::InvalidateRect(hWnd, nullptr, FALSE);
			}
			return 0;
		}

		case WM_DPICHANGED_AFTERPARENT:
		{
			pBuffer->destroy();
			::InvalidateRect(hWnd, nullptr, TRUE);
			break;
		}

		case WM_NCDESTROY:
		{
			restoreTechnologyOverride(hWnd, pBuffer);
			mgr.unregisterView(hWnd);
			::RemoveWindowSubclass(hWnd, subclassProc, uIdSubclass);
			delete pBuffer;
			break;
		}
	}

	return ::DefSubclassProc(hWnd, uMsg, wParam, lParam);
}

LRESULT EditorBackgroundMgr::handlePaint(HWND hWnd, EBPaintBuffer* pBuffer)
{
	PAINTSTRUCT ps{};
	HDC hPaintDC = ::BeginPaint(hWnd, &ps);
	if (!hPaintDC)
	{
		return 0;
	}

	if (ps.rcPaint.right <= ps.rcPaint.left || ps.rcPaint.bottom <= ps.rcPaint.top)
	{
		::EndPaint(hWnd, &ps);
		return 0;
	}

	RECT clientRc{};
	::GetClientRect(hWnd, &clientRc);
	pBuffer->prepare(hPaintDC, clientRc);

	int savedState = ::SaveDC(pBuffer->_hMemoryDC);
	::IntersectClipRect(pBuffer->_hMemoryDC, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right, ps.rcPaint.bottom);

	// Scintilla's WM_PRINTCLIENT content doesn't fill the whole background (it only
	// draws margins and text), so erase the back buffer with the editor background
	// colour first, otherwise the blended frames accumulate over old ones and the
	// display converges to a fully opaque video.
	{
		const COLORREF backColour = static_cast<COLORREF>(::SendMessage(hWnd, SCI_STYLEGETBACK, STYLE_DEFAULT, 0));
		HBRUSH hBackBrush = ::CreateSolidBrush(backColour);
		if (hBackBrush)
		{
			RECT fillRc = ps.rcPaint;
			::FillRect(pBuffer->_hMemoryDC, &fillRc, hBackBrush);
			::DeleteObject(hBackBrush);
		}
	}

	// let Scintilla paint its full content into the back buffer
	::DefSubclassProc(hWnd, WM_PRINT, reinterpret_cast<WPARAM>(pBuffer->_hMemoryDC), PRF_ERASEBKGND | PRF_CLIENT);

	::RestoreDC(pBuffer->_hMemoryDC, savedState);

	// blend the background frame over the rendered content
	HBITMAP hFrame = nullptr;
	LONG frameW = 0;
	LONG frameH = 0;
	if (lockFrame(&hFrame, &frameW, &frameH))
	{
		const BYTE alpha = static_cast<BYTE>((getOpacity() * 255 + 50) / 100);
		BLENDFUNCTION blendFunction = { AC_SRC_OVER, 0, alpha, 0 };

		// COLORONCOLOR: much faster than HALFTONE for per-frame video stretching
		::SetStretchBltMode(pBuffer->_hMemoryDC, COLORONCOLOR);
		::AlphaBlend(pBuffer->_hMemoryDC, 0, 0, clientRc.right, clientRc.bottom, _hFrameDC, 0, 0, frameW, frameH, blendFunction);

		unlockFrame();
	}

	::BitBlt(
		hPaintDC, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
		pBuffer->_hMemoryDC, ps.rcPaint.left, ps.rcPaint.top,
		SRCCOPY);

	::EndPaint(hWnd, &ps);
	return 0;
}
