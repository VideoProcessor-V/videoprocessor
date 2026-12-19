// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Live Activity Corner Toast — compiled libplacebo GPU texture upload, 5th pl_overlay
// attachment/re-attachment, per-frame snapshot builder, and thread-safe host state.
// Compiled into VideoProcessor-VPRenderer and VideoProcessor-VPRendererBeta (NotUsing PCH).

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "ActivityToastGpu.h"

#include <VP-V/core/ActivityToastModel.h>
#include <VP-V/core/RunningPathway.h>
#include <DebugLog.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>

#pragma warning(push)
#pragma warning(disable: 4244)
#include <libplacebo/colorspace.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>
#include <libplacebo/utils/upload.h>
#pragma warning(pop)

#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace Vpv
{
	namespace Diagnostics
	{
		namespace ActivityToastGpu
		{
			namespace
			{
				struct ToastState
				{
					mutable std::mutex mutex;
					std::vector<uint32_t> pendingBgra;
					int pendingWidth = 0;
					int pendingHeight = 0;
					int pendingCorner = 0;
					uint64_t pendingSerial = 0;
					uint64_t appliedSerial = 0;
					VpvActivityToast::LiveActivitySnapshot latestSnapshot{};
					bool snapshotValid = false;
					std::atomic<uint64_t> dvRelatchCount{ 0 };
					bool hasLastResyncKey = false;
					uint64_t lastResyncKey = 0;
					uint64_t resyncSeq = 0;

					// Render-thread GPU state (destroyed on Lifecycle::GpuReleased before pl_d3d11_destroy).
					pl_gpu gpu = nullptr;
					pl_tex tex = nullptr;
					int texWidth = 0;
					int texHeight = 0;
					int appliedCorner = 0;
					int baseOverlayCount = 0;
					pl_overlay mergedOverlays[kMaxMergedOverlays]{};
					pl_overlay toastOverlay{};
					pl_overlay_part toastPart{};
					RetryGeometry retryGeom{};
					bool toastAttachedThisFrame = false;
					bool uploadFailureLogged = false;
					std::vector<uint32_t> rgbaStaging;

					void ReleaseTexture()
					{
						if (gpu && tex)
							pl_tex_destroy(gpu, &tex);
						tex = nullptr;
						texWidth = 0;
						texHeight = 0;
						toastAttachedThisFrame = false;
					}
				};

				std::mutex& HostStatesMutex()
				{
					static std::mutex m;
					return m;
				}

				std::map<const void*, std::shared_ptr<ToastState>>& HostStates()
				{
					static std::map<const void*, std::shared_ptr<ToastState>> states;
					return states;
				}

				std::atomic<uint32_t>& ActiveHostCount()
				{
					static std::atomic<uint32_t> count{ 0 };
					return count;
				}

				std::atomic<uint64_t>& HostStatesGeneration()
				{
					static std::atomic<uint64_t> gen{ 1 };
					return gen;
				}

				struct ThreadLocalHostCache
				{
					uint64_t gen = 0;
					const void* host = nullptr;
					std::weak_ptr<ToastState> state;
				};

				ThreadLocalHostCache& LocalHostCache()
				{
					thread_local ThreadLocalHostCache cache;
					return cache;
				}

				void ReleaseAndEraseHost(const void* host)
				{
					if (!host)
						return;
					std::shared_ptr<ToastState> state;
					{
						std::lock_guard<std::mutex> mapLock(HostStatesMutex());
						const auto it = HostStates().find(host);
						if (it != HostStates().end())
						{
							state = std::move(it->second);
							HostStates().erase(it);
							ActiveHostCount().fetch_sub(1u, std::memory_order_release);
							HostStatesGeneration().fetch_add(1u, std::memory_order_release);
						}
					}
					if (state)
					{
						std::lock_guard<std::mutex> lock(state->mutex);
						state->ReleaseTexture();
						state->gpu = nullptr;
					}
				}

				void RegisterLifecycleForHost(const void* host)
				{
					if (!host)
						return;
					LifecycleRegistry::Instance().Register(
						host,
						[host]() { ReleaseAndEraseHost(host); },
						[host]() { ForgetHostOnDestroy(host); });
				}

				std::shared_ptr<ToastState> EnsureState(const void* host)
				{
					if (!host)
						return nullptr;
					const uint64_t curGen = HostStatesGeneration().load(std::memory_order_acquire);
					ThreadLocalHostCache& cached = LocalHostCache();
					if (cached.gen == curGen && cached.host == host)
					{
						if (std::shared_ptr<ToastState> hit = cached.state.lock())
							return hit;
					}
					std::shared_ptr<ToastState> state;
					bool created = false;
					uint64_t newGen = curGen;
					{
						std::lock_guard<std::mutex> mapLock(HostStatesMutex());
						auto& states = HostStates();
						const auto it = states.find(host);
						if (it != states.end())
							state = it->second;
						else
						{
							state = std::make_shared<ToastState>();
							states.emplace(host, state);
							ActiveHostCount().fetch_add(1u, std::memory_order_release);
							newGen = HostStatesGeneration().fetch_add(1u, std::memory_order_release) + 1u;
							created = true;
						}
					}
					cached.gen = newGen;
					cached.host = host;
					cached.state = state;
					if (created)
						RegisterLifecycleForHost(host);
					return state;
				}

				std::shared_ptr<ToastState> LoadState(const void* host)
				{
					if (!host)
						return nullptr;
					const uint64_t curGen = HostStatesGeneration().load(std::memory_order_acquire);
					ThreadLocalHostCache& cached = LocalHostCache();
					if (cached.gen == curGen && cached.host == host)
					{
						if (std::shared_ptr<ToastState> hit = cached.state.lock())
							return hit;
					}
					std::lock_guard<std::mutex> mapLock(HostStatesMutex());
					const auto& states = HostStates();
					const auto it = states.find(host);
					if (it == states.end())
						return nullptr;
					cached.gen = curGen;
					cached.host = host;
					cached.state = it->second;
					return it->second;
				}
			}

			bool SetOverlay(const void* host, const uint32_t* bgraPixels,
				int width, int height, int strideBytes, int corner)
			{
				const std::shared_ptr<ToastState> state = EnsureState(host);
				if (!state)
					return false;
				if (!bgraPixels || width <= 0 || height <= 0)
				{
					std::lock_guard<std::mutex> lock(state->mutex);
					state->pendingBgra.clear();
					state->pendingWidth = 0;
					state->pendingHeight = 0;
					state->pendingCorner = corner;
					++state->pendingSerial;
					return true;
				}
				if (Vpv::RunningPathway::Original())
				{
					std::lock_guard<std::mutex> lock(state->mutex);
					state->pendingBgra.clear();
					state->pendingWidth = 0;
					state->pendingHeight = 0;
					state->pendingCorner = corner;
					++state->pendingSerial;
					return false;
				}
				constexpr int kMaxOverlayWidth = 8192;
				constexpr int kMaxOverlayHeight = 4096;
				if (width > kMaxOverlayWidth || height > kMaxOverlayHeight)
					return false;
				const size_t minRowBytes = static_cast<size_t>(width) * sizeof(uint32_t);
				const size_t srcRowBytes = strideBytes > 0 ? static_cast<size_t>(strideBytes) : minRowBytes;
				if (srcRowBytes < minRowBytes)
					return false;

				std::vector<uint32_t> copied(static_cast<size_t>(width) * static_cast<size_t>(height));
				const char* srcBytes = reinterpret_cast<const char*>(bgraPixels);
				for (int row = 0; row < height; ++row)
				{
					std::memcpy(copied.data() + static_cast<size_t>(row) * static_cast<size_t>(width),
						srcBytes + static_cast<size_t>(row) * srcRowBytes, minRowBytes);
				}

				std::lock_guard<std::mutex> lock(state->mutex);
				state->pendingBgra.swap(copied);
				state->pendingWidth = width;
				state->pendingHeight = height;
				state->pendingCorner = corner;
				++state->pendingSerial;
				return true;
			}

			bool GetSnapshot(const void* host, VpvActivityToast::LiveActivitySnapshot& snapshot)
			{
				snapshot = VpvActivityToast::LiveActivitySnapshot();
				if (Vpv::RunningPathway::Original())
				{
					snapshot.originalPathway = true;
					return false;
				}
				const std::shared_ptr<ToastState> state = LoadState(host);
				if (!state)
					return false;
				std::lock_guard<std::mutex> lock(state->mutex);
				if (state->latestSnapshot.originalPathway)
				{
					snapshot.originalPathway = true;
					return false;
				}
				if (!state->snapshotValid || !state->latestSnapshot.active)
					return false;
				snapshot = state->latestSnapshot;
				return true;
			}

			void NoteDvRelatch(const void* host)
			{
				if (Vpv::RunningPathway::Original())
					return;
				const std::shared_ptr<ToastState> state = EnsureState(host);
				if (state)
					state->dvRelatchCount.fetch_add(1, std::memory_order_relaxed);
			}

			void ReleaseForOriginalPathway(const void* host)
			{
				const std::shared_ptr<ToastState> state = LoadState(host);
				if (!state)
					return;
				std::lock_guard<std::mutex> lock(state->mutex);
				state->ReleaseTexture();
				state->gpu = nullptr;
				state->pendingBgra.clear();
				state->pendingBgra.shrink_to_fit();
				state->pendingWidth = 0;
				state->pendingHeight = 0;
				state->snapshotValid = false;
				state->latestSnapshot = VpvActivityToast::LiveActivitySnapshot();
				state->latestSnapshot.originalPathway = true;
				state->appliedSerial = state->pendingSerial;
			}

			void ForgetHostOnDestroy(const void* host)
			{
				if (!host)
					return;
				LifecycleRegistry::Instance().Register(host, nullptr);
				std::shared_ptr<ToastState> state;
				{
					std::lock_guard<std::mutex> mapLock(HostStatesMutex());
					const auto it = HostStates().find(host);
					if (it != HostStates().end())
					{
						state = std::move(it->second);
						HostStates().erase(it);
						ActiveHostCount().fetch_sub(1u, std::memory_order_release);
						HostStatesGeneration().fetch_add(1u, std::memory_order_release);
					}
				}
				if (state)
				{
					std::lock_guard<std::mutex> lock(state->mutex);
					state->gpu = nullptr;
					state->tex = nullptr;
					state->texWidth = 0;
					state->texHeight = 0;
					state->toastAttachedThisFrame = false;
					state->pendingBgra.clear();
					state->pendingBgra.shrink_to_fit();
					state->rgbaStaging.clear();
					state->rgbaStaging.shrink_to_fit();
					state->pendingWidth = 0;
					state->pendingHeight = 0;
					state->snapshotValid = false;
				}
			}

			bool UpdateFrameAndOverlay(const void* host, bool originalPathway, const FrameInput& in)
			{
				if (originalPathway)
				{
					if (ActiveHostCount().load(std::memory_order_acquire) == 0u)
						return false;
					const std::shared_ptr<ToastState> existing = LoadState(host);
					if (existing)
					{
						bool needsRelease = false;
						{
							std::lock_guard<std::mutex> lock(existing->mutex);
							needsRelease = (existing->tex != nullptr || existing->snapshotValid || !existing->pendingBgra.empty());
						}
						if (needsRelease)
							ReleaseForOriginalPathway(host);
					}
					return false;
				}
				if (!host || !in.baseTarget || !in.renderImage || !in.target)
					return false;

				const std::shared_ptr<ToastState> state = EnsureState(host);
				if (!state)
					return false;
				const pl_frame& baseTarget = *in.baseTarget;
				const pl_frame& renderImage = *in.renderImage;
				pl_frame& target = *in.target;

				// ---- 1. Build structured LiveActivitySnapshot across all 5 signal groups ----
				VpvActivityToast::LiveActivitySnapshot snap;
				snap.frameSeq = in.sourceSequence;
				snap.active = true;
				snap.originalPathway = false;

				const double srcCropW = std::fabs(static_cast<double>(renderImage.crop.x1) - static_cast<double>(renderImage.crop.x0));
				const double srcCropH = std::fabs(static_cast<double>(renderImage.crop.y1) - static_cast<double>(renderImage.crop.y0));
				const double dstCropW = std::fabs(static_cast<double>(target.crop.x1) - static_cast<double>(target.crop.x0));
				const double dstCropH = std::fabs(static_cast<double>(target.crop.y1) - static_cast<double>(target.crop.y0));
				const bool uncroppedRaster = (in.sourceWidth > 0 && in.sourceHeight > 0 &&
					srcCropW >= static_cast<double>(in.sourceWidth) - 2.0 &&
					srcCropH >= static_cast<double>(in.sourceHeight) - 2.0);
				if (uncroppedRaster && in.trustedActivePicture &&
					in.trustedR > in.trustedL && in.trustedB > in.trustedT)
				{
					snap.activePictureAspect = static_cast<double>(in.trustedR - in.trustedL) /
						static_cast<double>(in.trustedB - in.trustedT);
				}
				else if (srcCropW > 0.0 && srcCropH > 0.0)
				{
					snap.activePictureAspect = srcCropW / srcCropH;
				}
				else if (in.sourceWidth > 0 && in.sourceHeight > 0)
				{
					snap.activePictureAspect = static_cast<double>(in.sourceWidth) / static_cast<double>(in.sourceHeight);
				}
				snap.configuredScreenActive = in.configuredScreenTarget;
				snap.screenPhysicalAspect = in.screenPhysicalAspect;
				snap.anamorphicScale = in.anamorphicScale;
				snap.nlsMode = in.nlsMode;
				snap.nlsSubmitted = in.nlsSubmitted;
				snap.trustedActivePicture = in.trustedActivePicture;
				snap.sourceCropWidth = static_cast<int32_t>(std::lround(srcCropW));
				snap.sourceCropHeight = static_cast<int32_t>(std::lround(srcCropH));
				snap.targetCropWidth = static_cast<int32_t>(std::lround(dstCropW));
				snap.targetCropHeight = static_cast<int32_t>(std::lround(dstCropH));
				snap.sourceWidth = in.sourceWidth;
				snap.sourceHeight = in.sourceHeight;

				snap.subtitleDetected = in.subtitleDetected;
				snap.subtitleMoved = in.subtitleMoved;
				snap.subtitleDeltaY = in.subtitleMoved ? in.subtitleDeltaY : 0;
				snap.subtitleFromTopBar = in.subtitleMoved && in.subtitleFromTopBar;

				snap.pulldownFilmHz = in.pulldownFilmHz;
				snap.pulldownAcquiring = in.pulldownAcquiring;
				snap.displayRefreshHz = in.displayRefreshHz;
				snap.captureRateHz = in.captureRateHz;
				snap.dejudderReason = in.dejudderReason;
				snap.dejudderActive = (in.dejudderReason == 0);

				snap.rebaseFactorY = in.rebaseFactorY;
				snap.rebaseFactorX = in.rebaseFactorX;
				snap.rebaseFade = in.rebaseFade;
				snap.rebaseWarmupPending = in.rebaseWarmupPending;
				if (in.hasResyncIndicator)
				{
					const uint64_t key = (static_cast<uint64_t>(in.resyncEra) << 32) |
						static_cast<uint64_t>(in.resyncFullCount);
					if (state->hasLastResyncKey && key != state->lastResyncKey)
					{
						const uint32_t prevEra = static_cast<uint32_t>(state->lastResyncKey >> 32);
						const uint32_t prevFull = static_cast<uint32_t>(state->lastResyncKey & 0xFFFFFFFFull);
						if ((in.resyncEra == prevEra && in.resyncFullCount > prevFull) ||
							(in.resyncEra != prevEra && in.resyncFullCount > 0))
							++state->resyncSeq;
					}
					state->hasLastResyncKey = true;
					state->lastResyncKey = key;
				}
				snap.resyncSeq = state->resyncSeq + in.resyncFlushes;
				snap.dvRelatchCount = state->dvRelatchCount.load(std::memory_order_relaxed);
				snap.dvTunnelRgbFallback = in.dvTunnelRgbFallback;
				snap.dvTunnelActive = in.dvTunnelActive;
				snap.dvVpMapping = in.dvVpMapping;
				snap.dvDolbyStyle = in.dvDolbyStyle;

				if (snap.dvTunnelActive || renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION)
					snap.inputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::DolbyVision);
				else if (renderImage.color.transfer == PL_COLOR_TRC_PQ || (!in.dvTunnelRgbFallback && in.eotfCode == 1))
					snap.inputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Pq);
				else if (renderImage.color.transfer == PL_COLOR_TRC_HLG || (!in.dvTunnelRgbFallback && in.eotfCode == 2))
					snap.inputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Hlg);
				else if (pl_color_space_is_hdr(&renderImage.color))
					snap.inputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Pq);
				else
					snap.inputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Sdr);

				if (target.color.transfer == PL_COLOR_TRC_PQ)
					snap.outputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Pq);
				else if (target.color.transfer == PL_COLOR_TRC_HLG)
					snap.outputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Hlg);
				else if (pl_color_space_is_hdr(&target.color))
					snap.outputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Pq);
				else
					snap.outputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Sdr);

				if (in.ledModule)
				{
					snap.ledDriveActive = true;
					snap.ledDrivingProjector = in.ledModule->DrivingProjector();
					const LedDrive::DriverStatus ps = in.ledModule->ProjectorStatus();
					snap.ledLevel = ps.lastLight >= 0 ? ps.lastLight : ps.lastSentLight;
					snap.ledGain = in.ledModule->CurrentGain().gain;
				}
				VpvActivityToast::CopyFallbackHeading(snap, in.fallbackHeading);

				// ---- 2. Publish snapshot & check pending GPU overlay upload ----
				pl_gpu gpu = static_cast<pl_gpu>(in.gpu);
				bool needsSync = false;
				std::vector<uint32_t> pendingBgra;
				int pendingW = 0;
				int pendingH = 0;
				int pendingCorner = 0;
				{
					std::lock_guard<std::mutex> lock(state->mutex);
					state->latestSnapshot = snap;
					state->snapshotValid = true;
					if (!gpu || !baseTarget.planes[0].texture || (state->pendingSerial == 0 && state->tex == nullptr))
					{
						state->toastAttachedThisFrame = false;
						return false;
					}
					const bool deviceChanged = (state->gpu != gpu) && (!state->pendingBgra.empty() || state->tex != nullptr);
					if (state->pendingSerial != state->appliedSerial || deviceChanged)
					{
						needsSync = true;
						pendingBgra = state->pendingBgra;
						pendingW = state->pendingWidth;
						pendingH = state->pendingHeight;
						pendingCorner = state->pendingCorner;
						state->appliedSerial = state->pendingSerial;
					}
				}

				if (needsSync)
				{
					bool needRegister = false;
					{
						std::lock_guard<std::mutex> lock(state->mutex);
						if (state->gpu == nullptr || state->gpu != gpu)
							needRegister = true;
					}
					if (needRegister)
						RegisterLifecycleForHost(host);

					std::lock_guard<std::mutex> lock(state->mutex);
					if (state->gpu != nullptr && state->gpu != gpu)
					{
						state->tex = nullptr;
						state->texWidth = 0;
						state->texHeight = 0;
					}
					state->gpu = gpu;
					state->appliedCorner = pendingCorner;

					if (pendingW <= 0 || pendingH <= 0 ||
						pendingBgra.size() < static_cast<size_t>(pendingW) * static_cast<size_t>(pendingH))
					{
						state->ReleaseTexture();
						state->uploadFailureLogged = false;
					}
					else
					{
						const size_t count = static_cast<size_t>(pendingW) * static_cast<size_t>(pendingH);
						SwizzleBgraBufferToRgba(pendingBgra.data(), count, state->rgbaStaging);

						struct pl_plane_data plane{};
						plane.type = PL_FMT_UNORM;
						plane.width = pendingW;
						plane.height = pendingH;
						plane.pixel_stride = 4;
						plane.row_stride = static_cast<size_t>(pendingW) * 4u;
						plane.pixels = state->rgbaStaging.data();
						uint64_t masks[4] = { 0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0xFF000000u };
						pl_plane_data_from_mask(&plane, masks);
						if (!pl_upload_plane(gpu, nullptr, &state->tex, &plane))
						{
							state->ReleaseTexture();
							if (!state->uploadFailureLogged)
							{
								state->uploadFailureLogged = true;
								DebugLog::Log("Activity toast: GPU overlay texture upload failed"); // VPV-FALLBACK not-a-fallback: UI toast texture upload error logged once
							}
						}
						else
						{
							state->texWidth = pendingW;
							state->texHeight = pendingH;
							state->uploadFailureLogged = false;
						}
					}
				}

				std::lock_guard<std::mutex> lock(state->mutex);
				if (!state->tex)
				{
					state->toastAttachedThisFrame = false;
					return false;
				}

				// ---- 3. Compute placement & attach 5th pl_overlay ----
				const float dstW = static_cast<float>(baseTarget.planes[0].texture->params.w);
				const float dstH = static_cast<float>(baseTarget.planes[0].texture->params.h);
				VpvActivityToast::PlacementInput pin;
				pin.pictureRect = { target.crop.x0, target.crop.y0, target.crop.x1, target.crop.y1 };
				pin.outputRect = { 0.0f, 0.0f, dstW, dstH };
				pin.screenRect = { in.scrL, in.scrT, in.scrR, in.scrB };
				pin.bitmapWidth = state->tex->params.w;
				pin.bitmapHeight = state->tex->params.h;
				pin.corner = state->appliedCorner == static_cast<int>(VpvActivityToast::Corner::BottomRight)
					? VpvActivityToast::Corner::BottomRight : VpvActivityToast::Corner::BottomLeft;
				pin.anamorphicScale = in.anamorphicScale;
				pin.scaleOsd = in.scaleOsd;
				pin.screenHeight = in.screenHeight;

				state->retryGeom = {
					target.crop.x0, target.crop.y0, target.crop.x1, target.crop.y1,
					0.0f, 0.0f, dstW, dstH,
					in.scrL, in.scrT, in.scrR, in.scrB,
					in.screenHeight, in.anamorphicScale, in.scaleOsd,
					state->tex->params.w, state->tex->params.h, state->appliedCorner
				};

				const VpvActivityToast::PlacementResult placed = VpvActivityToast::ComputePlacement(pin);
				if (!placed.valid)
				{
					state->toastAttachedThisFrame = false;
					return false;
				}

				state->toastPart = {};
				state->toastPart.src = { 0.0f, 0.0f,
					static_cast<float>(state->tex->params.w),
					static_cast<float>(state->tex->params.h) };
				state->toastPart.dst = {
					placed.dstRect.left, placed.dstRect.top,
					placed.dstRect.right, placed.dstRect.bottom };

				state->toastOverlay = {};
				state->toastOverlay.tex = state->tex;
				state->toastOverlay.mode = PL_OVERLAY_NORMAL;
				state->toastOverlay.coords = PL_OVERLAY_COORDS_DST_FRAME;
				state->toastOverlay.repr = pl_color_repr_rgb;
				state->toastOverlay.repr.levels = PL_COLOR_LEVELS_FULL;
				state->toastOverlay.repr.alpha = PL_ALPHA_PREMULTIPLIED;
				state->toastOverlay.color = pl_color_space_srgb;
				state->toastOverlay.parts = &state->toastPart;
				state->toastOverlay.num_parts = 1;

				const int clampedBase = (!target.overlays || target.num_overlays < 0)
					? 0 : (target.num_overlays > kMaxBaseOverlays ? kMaxBaseOverlays : target.num_overlays);
				state->baseOverlayCount = clampedBase;
				state->toastAttachedThisFrame = AttachFifthOverlay(
					target.overlays, target.num_overlays, state->toastOverlay,
					state->mergedOverlays, target.overlays, target.num_overlays, false);
				return state->toastAttachedThisFrame;
			}

			bool ReattachOnRetry(const void* host, bool originalPathway,
				const pl_frame& destination, pl_frame& outDest)
			{
				outDest = destination;
				if (originalPathway)
					return false;
				const std::shared_ptr<ToastState> state = LoadState(host);
				if (!state)
					return false;
				std::lock_guard<std::mutex> lock(state->mutex);
				if (!state->toastAttachedThisFrame || !state->tex)
					return false;

				const bool overlaysStripped = (destination.overlays != state->mergedOverlays);
				const RetryOutcome outcome = RecomputeRetryPlacement(
					state->retryGeom, overlaysStripped,
					destination.crop.x0, destination.crop.y0, destination.crop.x1, destination.crop.y1);
				if (outcome.stripToast)
				{
					if (!overlaysStripped)
					{
						outDest.overlays = state->baseOverlayCount > 0 ? state->mergedOverlays : nullptr;
						outDest.num_overlays = state->baseOverlayCount;
					}
					return false;
				}
				if (!outcome.updated)
					return false;

				state->toastPart.dst = { outcome.dstL, outcome.dstT, outcome.dstR, outcome.dstB };
				if (overlaysStripped)
				{
					const int clampedBase = (!destination.overlays || destination.num_overlays < 0)
						? 0 : (destination.num_overlays > kMaxBaseOverlays ? kMaxBaseOverlays : destination.num_overlays);
					state->baseOverlayCount = clampedBase;
					return AttachFifthOverlay(destination.overlays, destination.num_overlays,
						state->toastOverlay, state->mergedOverlays, outDest.overlays, outDest.num_overlays, false);
				}
				state->mergedOverlays[state->baseOverlayCount] = state->toastOverlay;
				return true;
			}
		}
	}
}
