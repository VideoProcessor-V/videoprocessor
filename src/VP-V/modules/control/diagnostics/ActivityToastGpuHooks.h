// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <memory>
#include <string>

struct pl_frame;
namespace LedDrive { class LedDriveModule; }
namespace VpvActivityToast { struct LiveActivitySnapshot; }

namespace Vpv { namespace Diagnostics { namespace ActivityToastGpu {
struct FrameInput
{
	const void *host = nullptr, *gpu = nullptr;
	const pl_frame *baseTarget = nullptr, *renderImage = nullptr;
	pl_frame* target = nullptr;
	uint64_t sourceSequence = 0;
	int sourceWidth = 0, sourceHeight = 0;
	bool configuredScreenTarget = false, scaleOsd = false, trustedActivePicture = false;
	double configuredScreenAspect = 0.0, anamorphicScale = 1.0;
	float scrL = 0.0f, scrT = 0.0f, scrR = 0.0f, scrB = 0.0f, screenHeight = 0.0f;
	double screenPhysicalAspect = 0.0;
	int trustedL = 0, trustedT = 0, trustedR = 0, trustedB = 0;
	uint8_t nlsMode = 0;
	bool nlsSubmitted = false, subtitleDetected = false, subtitleMoved = false, subtitleFromTopBar = false;
	int32_t subtitleDeltaY = 0;
	double pulldownFilmHz = 0.0;
	bool pulldownAcquiring = false;
	double displayRefreshHz = 0.0, captureRateHz = 0.0;
	uint8_t dejudderReason = 1;
	double rebaseFactorY = 1.0, rebaseFactorX = 1.0, rebaseFade = 1.0;
	bool rebaseWarmupPending = false;
	uint64_t resyncFlushes = 0;
	bool hasResyncIndicator = false;
	uint32_t resyncEra = 0, resyncFullCount = 0;
	bool dvTunnelActive = false, dvTunnelRgbFallback = false, dvVpMapping = false, dvDolbyStyle = false;
	int eotfCode = 0;
	std::shared_ptr<LedDrive::LedDriveModule> ledModule;
	std::string fallbackHeading;
};

bool SetOverlay(const void* host, const uint32_t* bgraPixels, int width, int height, int strideBytes, int corner);
bool GetSnapshot(const void* host, VpvActivityToast::LiveActivitySnapshot& snapshot);
void NoteDvRelatch(const void* host);
static constexpr const char* kHostInstanceIdIid = "vpv.activity_toast.host_id.v1";

struct IHostInstanceId
{
	virtual uint64_t GetHostInstanceId() const = 0;
protected:
	~IHostInstanceId() = default;
};

void ReleaseForOriginalPathway(const void* host);
void ForgetHostOnDestroy(const void* host);
bool UpdateFrameAndOverlay(const void* host, bool originalPathway, const FrameInput& in);
bool ReattachOnRetry(const void* host, bool originalPathway, const pl_frame& destination, pl_frame& outDest);
} } }
