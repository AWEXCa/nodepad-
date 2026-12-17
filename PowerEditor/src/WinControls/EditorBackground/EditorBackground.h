// This file is part of Notepad++ project
// Copyright (C)2024 Notepad++ contributors

// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License
// as published by the Free Software Foundation; either
// version 2 of the License, or (at your option) any later version.
//
// Note that the GNU General Public License does not permit
// incorporating this program into proprietary programs

#pragma once

#include <windows.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Parameters.h" // EBBgMode

// custom notification: a new video background frame is available
constexpr UINT EB_WM_FRAME = WM_APP + 0x0E9;

// Media Foundation based background video decoder (muted, looping).
// The playback rate and the output resolution are snapshots taken when the
// player is opened, so the decoding thread can read them without locking.
class VideoBackgroundPlayer
{
public:
	VideoBackgroundPlayer() = default;
	~VideoBackgroundPlayer();
	VideoBackgroundPlayer(const VideoBackgroundPlayer&) = delete;
	VideoBackgroundPlayer& operator=(const VideoBackgroundPlayer&) = delete;

	void open(const wchar_t* filePath, unsigned int fps, LONG heightCap);
	void close();

private:
	void decodeLoop();

	std::unique_ptr<std::thread> _thread;
	std::atomic<bool> _running = false;
	std::wstring _filePath;
	unsigned int _fps = 20;    // target playback rate in frames per second
	LONG _heightCap = 1080;    // output height cap in pixels (0 = native resolution)
};

// Per-view paint buffer used by the subclassed Scintilla window
struct EBPaintBuffer
{
	HDC _hMemoryDC = nullptr;
	HBITMAP _hBufferBitmap = nullptr;
	HBITMAP _hDefaultBitmap = nullptr;
	SIZE _size{};

	// SC_TECHNOLOGY_* value saved before we temporarily switch the view to
	// SC_TECHNOLOGY_DIRECTWRITEDC (see applyTechnologyOverride). -1 means "not
	// overridden". DirectWrite/DirectWriteRetain/DirectWrite1 render directly to
	// the screen HwndRenderTarget/DXGI swap chain and ignore the DC passed to
	// WM_PRINTCLIENT, which would paint unblended (white) editor content onto the
	// screen during partial repaints. DirectWriteDC binds to the supplied DC, so
	// our back-buffer blending works correctly for every repaint.
	int _savedTechnology = -1;

	void prepare(HDC hOriginalDC, const RECT& clientRc);
	void destroy() noexcept;
};

// Manager of the editor background feature: holds the current background frame
// (image or video), subclasses the Scintilla view windows and blends the frame
// over the rendered editor content with a configurable global alpha.
class EditorBackgroundMgr
{
public:
	static EditorBackgroundMgr& getInstance();

	void applySettings(EBBgMode mode, const std::wstring& path, unsigned char opacity, unsigned char videoFps, unsigned short videoQuality);
	bool isActive() const
	{
		return _mode != EBBgMode::none && _frameValid;
	}
	EBBgMode getMode() const
	{
		return _mode;
	}
	unsigned char getOpacity() const
	{
		return _opacity;
	}

	bool lockFrame(HBITMAP* hBmp, LONG* width, LONG* height);
	void unlockFrame();

	// subclass the Scintilla view windows (called once per view at startup)
	void subclass(HWND hView);
	void unregisterView(HWND hView);

	bool isAnyViewVisible() const;

	// --- called by the video decoder thread ---
	void resizeFrame(LONG reqW, LONG reqH, LONG heightCap, LONG* outW, LONG* outH);
	void setFramePixels(const void* pixels, LONG srcStrideAbs, LONG srcW, LONG srcH, bool bottomUp);
	void notifyFrameReady();
	void onVideoFailed();

private:
	EditorBackgroundMgr() = default;
	~EditorBackgroundMgr();
	EditorBackgroundMgr(const EditorBackgroundMgr&) = delete;
	EditorBackgroundMgr& operator=(const EditorBackgroundMgr&) = delete;

	bool rebuildFrameLocked(LONG width, LONG height); // _frameMutex must be held
	void destroyFrameLocked();                        // _frameMutex must be held
	void loadImage(const std::wstring& path);
	void stopVideoPlayer();
	void redrawViews();
	void applyTechnologyOverrideToAll(bool enable);

	static LRESULT CALLBACK subclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData);
	LRESULT handlePaint(HWND hWnd, EBPaintBuffer* pBuffer);

	// settings (UI thread only)
	EBBgMode _mode = EBBgMode::none;
	std::wstring _path;
	unsigned char _opacity = 30;
	unsigned char _videoFps = 20;      // background video playback rate, 5-60 fps
	unsigned short _videoQuality = 1080; // video height cap in pixels (0 = native)

	// shared frame, protected by _frameMutex (video thread <-> UI thread)
	mutable std::mutex _frameMutex;
	HBITMAP _hFrame = nullptr;
	void* _frameBits = nullptr;
	SIZE _frameSize{};
	bool _frameValid = false;

	// view registry, protected by _frameMutex
	std::vector<std::pair<HWND, EBPaintBuffer*>> _views;

	// UI thread only
	HDC _hFrameDC = nullptr;
	HBITMAP _hFrameDCOldBmp = nullptr;

	std::unique_ptr<VideoBackgroundPlayer> _videoPlayer;
};
