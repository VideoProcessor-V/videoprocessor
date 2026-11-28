/*
 * Copyright(C) 2021 Dennis Fleurbaaij <mail@dennisfleurbaaij.com>
 *
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */

#include <pch.h>

#include "VideoState.h"
#include <P210FrameLayout.h>

uint32_t TwoPlane420RowBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height);
uint32_t TwoPlane420FrameBytesPolicy(VideoFrameEncoding encoding, unsigned int width, unsigned int height, uint32_t rowBytes);


VideoState::VideoState(const VideoState& other):
	m_refCount(0)   // Bug hunt 2026-10-17: a copy is a new object with its own count
{
	valid = other.valid;
	displayMode = other.displayMode;
	videoFrameEncoding = other.videoFrameEncoding;
	eotf = other.eotf;
	colorspace = other.colorspace;
	invertedVertical = other.invertedVertical;
	dolbyVisionTunnel = other.dolbyVisionTunnel;
	hdrInferred = other.hdrInferred;
	dolbyVisionVsif = other.dolbyVisionVsif;   // DV input fixes 2026-10-18
	rgbTunnelBytesPreserved = other.rgbTunnelBytesPreserved;
	tunnelSdrRgbRange = other.tunnelSdrRgbRange;

	// Deepcopy
	if (other.hdrData)
	{
		hdrData = std::make_shared<HDRData>(*other.hdrData);
	}
	else
	{
		hdrData = nullptr;
	}
}


HRESULT	VideoState::QueryInterface(REFIID iid, LPVOID* ppv)
{
	if (!ppv)
		return E_INVALIDARG;

	// Initialise the return result
	*ppv = nullptr;

	// Obtain the IUnknown interface and compare it the provided REFIID
	if (iid == IID_IUnknown)
	{
		*ppv = this;
		AddRef();
		return S_OK;
	}

	return E_NOINTERFACE;
}


ULONG VideoState::AddRef(void)
{
	return ++m_refCount;
}


ULONG VideoState::Release(void)
{
	ULONG newRefValue = --m_refCount;
	if (newRefValue == 0)
		delete this;

	return newRefValue;
}


uint32_t VideoState::BytesPerRow() const
{
	// See docs/bmd_pixel_formats.pdf also in "Blackmagic DeckLink SDK.pdf" from v 12.0

	switch (videoFrameEncoding)
	{
	case VideoFrameEncoding::UYVY:
	case VideoFrameEncoding::HDYC:
		return displayMode->FrameWidth() * 16 / 8;  // 2 bytes per pixel

	case VideoFrameEncoding::V210:
		return ((displayMode->FrameWidth() + 47) / 48) * 128;
	case VideoFrameEncoding::P210:
	{
		P210FrameLayout layout;
		if (!displayMode || !GetP210FrameLayout(displayMode->FrameWidth(), displayMode->FrameHeight(), layout))
			throw std::runtime_error("Invalid native P210 frame geometry");
		return static_cast<uint32_t>(layout.rowBytes);
	}
	case VideoFrameEncoding::P010:
		return TwoPlane420RowBytesPolicy(videoFrameEncoding, displayMode->FrameWidth(), displayMode->FrameHeight());

	case VideoFrameEncoding::ARGB_8BIT:
	case VideoFrameEncoding::BGRA_8BIT:
		return displayMode->FrameWidth() * 4;  // 4 bytes per pixel (32-bit ARGB/BGRA)

	case VideoFrameEncoding::R210:
	case VideoFrameEncoding::R10b:
	case VideoFrameEncoding::R10l:
		return ((displayMode->FrameWidth() + 63) / 64) * 256;

	case VideoFrameEncoding::R12B:
	case VideoFrameEncoding::R12L:
		return ((displayMode->FrameWidth() * 36) / 8);

	case VideoFrameEncoding::NV12:
	case VideoFrameEncoding::P016:
		return TwoPlane420RowBytesPolicy(videoFrameEncoding, displayMode->FrameWidth(), displayMode->FrameHeight());
	}

	throw std::runtime_error("Don't know how to calculate row bytes for given format");
}


uint32_t VideoState::BytesPerFrame() const
{
	if (videoFrameEncoding == VideoFrameEncoding::P210)
	{
		P210FrameLayout layout;
		if (!displayMode || !GetP210FrameLayout(displayMode->FrameWidth(), displayMode->FrameHeight(), layout))
			throw std::runtime_error("Invalid native P210 frame geometry");
		return static_cast<uint32_t>(layout.frameBytes);
	}
	if (VideoFrameEncodingIsTwoPlane420(videoFrameEncoding))
		return TwoPlane420FrameBytesPolicy(videoFrameEncoding, displayMode->FrameWidth(), displayMode->FrameHeight(), BytesPerRow());
	return BytesPerRow() * displayMode->FrameHeight();
}
