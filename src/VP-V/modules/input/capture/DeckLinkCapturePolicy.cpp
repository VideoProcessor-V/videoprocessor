// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#pragma warning(disable : 26812)  // class enum over class in BM API

#include <VP-V/modules/input/capture/DeckLinkCapturePolicy.h>
#include <blackmagic_decklink/BlackMagicDeckLinkTranslate.h>

namespace VpvCapturePolicy
{
	double DeckLinkDeliveryModeFps(
		BMDTimeValue frameDuration, BMDTimeScale timeScale, BMDDisplayMode mode)
	{
		// audit 2026-10-16 (DIV-CAP-01): card's GetFrameRate preferred; table fallback returns 0 on unknown mode.
		if (frameDuration > 0 && timeScale > 0)
			return static_cast<double>(timeScale) / static_cast<double>(frameDuration);
		try
		{
			return FPS(mode);
		}
		catch (...)
		{
			return 0.0;
		}
	}
}
