// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <DeckLinkAPI_h.h>

namespace VpvCapturePolicy
{
	double DeckLinkDeliveryModeFps(BMDTimeValue frameDuration, BMDTimeScale timeScale, BMDDisplayMode mode);
}
