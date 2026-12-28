// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Primary SkeletonModule TU: shared singletons, Bundle implementation, U7 SceneFacts/SceneVerdict,
// OnAfterPresent, and constructor/destructor (split across SkeletonModule*.cpp in Wave C.4).
#include <pch.h>
#include "SkeletonModuleInternal.h"

namespace Vpv
{
	namespace Skeleton
	{
		const uint64_t kReconfigureMinFrames = 60;
		const uint64_t kVramReplanMinGapFrames = kReconfigureMinFrames;

			uint64_t SteadyUs()
			{
				return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			}

			std::atomic<unsigned long long>& Faults()
			{
				static std::atomic<unsigned long long> n{ 0 };
				return n;
			}

			bool SameDims(Dims a, Dims b) { return a.width == b.width && a.height == b.height; }

			// The engine of a renderer through the hub's query (null when none is registered or the renderer has no engine yet).
			VpMotion::IVectorEngine* DefaultEngine(const void* host)
			{
				VpMotion::IVectorEngineDirectory* dir = static_cast<VpMotion::IVectorEngineDirectory*>(RendererExtension::Query(VpMotion::kVectorEngineQueryId));
				return dir ? dir->EngineFor(host) : nullptr;
			}

			// A consumer that reads a camera product: the camera fit is wanted (the vector engine must run).
			bool ReadsCameraProduct(const VpSkeleton::ConsumerDecl& c)
			{
				for (size_t i = 0; i < c.count; ++i)
				{
					const VpSkeleton::ProductId p = c.consumes[i].product;
					if (p == VpSkeleton::kP7CameraFit || p == VpSkeleton::kP8CameraLabels || p == VpSkeleton::kP9CameraSmoothed || p == VpSkeleton::kP7gCameraGuide || p == VpSkeleton::kCameraFitField)
						return true;
				}
				return false;
			}

			// 15c-c8: a consumer that reads the engine's pair or field (published by the engine feed, never made by the lane).
			bool ReadsEngineProduct(const VpSkeleton::ConsumerDecl& c)
			{
				for (size_t i = 0; i < c.count; ++i)
				{
					const VpSkeleton::ProductId p = c.consumes[i].product;
					if (p == VpSkeleton::kP2VectorPair || p == VpSkeleton::kP2mMatcherPair || p == VpSkeleton::kP3AnalysisField)
						return true;
				}
				return false;
			}

			// W23-4p (G-T1): a consumer that reads any skeleton GPU product (P10 grain split, P11 region block stats, P12 light level).
			bool ReadsGpuProduct(const VpSkeleton::ConsumerDecl& c)
			{
				for (size_t i = 0; i < c.count; ++i)
				{
					const VpSkeleton::ProductId p = c.consumes[i].product;
					if (p == VpSkeleton::kP10GrainSplit || p == VpSkeleton::kP11RegionBlockStats || p == VpSkeleton::kP12LightLevel
						|| p == VpSkeleton::kCodingEvidence || p == VpSkeleton::kQualityPattern
						|| p == VpSkeleton::kQualityPatternCausal || p == VpSkeleton::kFocusMap)
						return true;
				}
				return false;
			}

			std::atomic<unsigned long long>& DispatchersCreated()
			{
				static std::atomic<unsigned long long> n{ 0 };
				return n;
			}

			GrainSplit::Storage RequestedStorage(const Settings& s)
			{
				return s.grainStorage == GrainStorage::Compact ? GrainSplit::Storage::Compact : GrainSplit::Storage::Full;
			}

			// The render device's adapter LUID (HighPart << 32 | LowPart), read the way QueryCard reads it; 0 = unknown (no device, or the
			// adapter cannot be queried). The face detector runs on exactly this adapter.
			uint64_t RenderAdapterLuid(void* device)
			{
				ID3D11Device* dev = static_cast<ID3D11Device*>(device);
				if (!dev)
					return 0;
				Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
				Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
				DXGI_ADAPTER_DESC desc = {};
				if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
					FAILED(adapter->GetDesc(&desc)))
					return 0;
				return (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
					static_cast<uint64_t>(desc.AdapterLuid.LowPart);
			}

			// VRAM and adapter facts for the tier plan: the render device's adapter, local segment. A failure
			// leaves zeros and says why (shown, not silent).
			bool QueryCard(void* device, CardProfile& card, std::string& why)
			{
				MEMORYSTATUSEX mem = {};
				mem.dwLength = sizeof(mem);
				if (GlobalMemoryStatusEx(&mem))
					card.systemRamFreeBytes = static_cast<uint64_t>(mem.ullAvailPhys);
				ID3D11Device* dev = static_cast<ID3D11Device*>(device);
				if (!dev)
				{
					why = "no render device (video memory unknown)";
					return false;
				}
				Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
				Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
				Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
				if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
					FAILED(adapter.As(&adapter3)))
				{
					why = "the adapter cannot report video memory";
					return false;
				}
				DXGI_ADAPTER_DESC desc = {};
				if (SUCCEEDED(adapter->GetDesc(&desc)))
					card.key.luid = (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
						static_cast<uint64_t>(desc.AdapterLuid.LowPart);
				// W2-C1 (B9): the motion engine's reading of the same adapter, when at most a second old (one DXGI reading a second).
				uint64_t sharedUsage = 0, sharedBudget = 0;
				if (card.key.luid != 0 && VpSkeleton::VramUsers::Instance().LastBudget(card.key.luid, sharedUsage, sharedBudget,
					static_cast<double>(GetTickCount64()) / 1000.0))
				{
					card.vramBudgetBytes = sharedBudget;
					card.vramUsageBytes = sharedUsage;
					return true;
				}
				DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
				if (FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
				{
					why = "QueryVideoMemoryInfo failed";
					return false;
				}
				card.vramBudgetBytes = info.Budget;
				card.vramUsageBytes = info.CurrentUsage;
				return true;
			}

		uint64_t Bundle::NextBundleEpoch() noexcept
		{
			static std::atomic<uint64_t> next{ 1 };
			return next.fetch_add(1, std::memory_order_relaxed);
		}

		Bundle::Bundle(Dims d, uint64_t seq, const std::function<uint64_t()>& clock, const GpuWiring& gpuWiring,
				std::shared_ptr<VpSkeleton::SkeletonMemo> hostMemo, VpSkeleton::LaneLeaseOf leaseOf,
				const std::shared_ptr<const SkeletonModule::QualityPatternProducerFactory>& qualityFactory,
				const std::atomic<bool>* entranceDriven, const void* hostPtr,
				VpSkeleton::AnalysisLane::LiveFill externalLiveFill,
				Vpv::TapSource::Counters* tapCounters)
			: dims(d), createdSeq(seq), wiring(gpuWiring), memo(std::move(hostMemo)), host(hostPtr),
			  registry(MakeRegistry(gpuWiring, 0.0, 0, d)),
			  p1(new VpLaneProducts::HalfLumaProducer(clock)), p4(d, clock), lane(std::shared_ptr<VpIndicator::Indicator>(), clock), threads(lane)
			{
				lane.SetExternalSeal(true);   // FrameSeal owns the one seal
				lane.SetDeferAheadOnDiscontinuity(true);   // Begin() triggers Configure on NeedsDiscontinuityRebuild(seq)
				// A11: log distinct (seq, reason) P1 WaitingSlot transitions so ring/pin/fence waits are observed directly.
				lane.SetWaitSlotSink([](VpSkeleton::ProductId id, uint64_t waitSeq, VpSkeleton::WaitSlotReason reason, uint8_t ring, uint64_t sealed) {
					if (id == VpSkeleton::kP1HalfLuma)
					{
						DebugLog::Log("Skeleton: P1 WaitingSlot seq=%llu reason=%s ring=%u sealed=%llu",
							static_cast<unsigned long long>(waitSeq),
							VpSkeleton::WaitSlotReasonName(reason),
							static_cast<unsigned>(ring),
							static_cast<unsigned long long>(sealed));
					}
				});
				if (externalLiveFill)
					lane.SetExternalLiveFill(std::move(externalLiveFill));
				lane.RegisterProducer(p1.get());
				lane.RegisterProducer(&p4);
				// The P15 / P15c frame-role producers (FP3): built here per lane from the factory, owned by this bundle, registered before the
				// worker threads start exactly like p1 / p4. Idle until a consumer puts their node in the graph.
				if (qualityFactory && *qualityFactory)
				{
					qualityP15 = (*qualityFactory)(hostPtr, VpSkeleton::kQualityPattern);
					qualityP15c = (*qualityFactory)(hostPtr, VpSkeleton::kQualityPatternCausal);
					if (qualityP15) lane.RegisterProducer(qualityP15.get());
					if (qualityP15c) lane.RegisterProducer(qualityP15c.get());
				}
				lane.RegisterCpuLiveCompute(VpSkeleton::kP1HalfLuma,
					[](const VpSkeleton::Node&, const SourceFrameView* v, const std::array<const uint8_t*, VpSkeleton::kMaxInputs>&,
						uint8_t* dst, size_t n) { return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n); });
				lane.RegisterCpuLiveCompute(VpSkeleton::kP4SourceStats,
					[d](const VpSkeleton::Node&, const SourceFrameView*, const std::array<const uint8_t*, VpSkeleton::kMaxInputs>& in,
						uint8_t* dst, size_t n) { return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], d, dst, n); });
				if (wiring.dispatcher != nullptr)
				{
					// Producers are registered BEFORE the worker threads start (RegisterProducer asserts). Without
					// skeleton_gpu_gap the GPU products have no lane producer: they are in-render-only.
					if (wiring.gapAhead)
					{
						AddGpuJob(VpSkeleton::kP10GrainSplit, job10);
						AddGpuJob(VpSkeleton::kP11RegionBlockStats, job11);
						AddGpuJob(VpSkeleton::kP12LightLevel, job12);
						if (job12)
						{
							// P12(N) needs P12(N-1) (the one-pole state): readable in the ring or live, else Begin says no.
							SkeletonGpuDispatcher* disp = wiring.dispatcher;
							VpLaneProducts::WireLightLevelGates(*job12, &lane,
								[disp]() { return disp->Available(VpSkeleton::kP12LightLevel); },
								&lightPendingAsNone, entranceDriven);
						}
					}
					// The dispatcher serves the GPU products; their live (in-render) form is only RECORDED here and runs at
					// the Entrance phase (RunDeferredLive, M2 P4): until then those fills stay pending (shown).
					lane.SetGpuDispatcher(wiring.dispatcher);
					lane.SetGpuLiveDeferred(true);
					wiring.dispatcher->SetLane(&lane);
					// G1: resolve P13 GPU source planes so SkeletonGpuDispatcher builds the R16 tap directly on GPU.
					std::weak_ptr<VpSkeleton::SkeletonMemo> weakMemo = memo;
					wiring.dispatcher->SetEpochSource([weakMemo]() -> uint64_t {
						const std::shared_ptr<VpSkeleton::SkeletonMemo> m = weakMemo.lock();
						return m ? m->Epoch() : 0u;
					});
					if (!wiring.p13Tap)
					{
						wiring.dispatcher->SetP13Lookup(nullptr);
					}
					else
					{
						auto lastTapCounted = std::make_shared<std::pair<uint64_t, uint64_t>>(~uint64_t(0), ~uint64_t(0));
						wiring.dispatcher->SetP13Lookup([weakMemo, tapCounters, lastTapCounted](uint64_t seq, SkeletonGpuDispatcher::P13TapSource* out) -> bool {
							const std::shared_ptr<VpSkeleton::SkeletonMemo> m = weakMemo.lock();
							if (!m || !out)
								return false;
							const uint64_t epoch = m->Epoch();
							auto countOnce = [tapCounters, lastTapCounted, epoch, seq](Vpv::TapSource::Cause cause) {
								if (!tapCounters)
									return;
								if (lastTapCounted->first == epoch && lastTapCounted->second == seq)
									return;
								lastTapCounted->first = epoch;
								lastTapCounted->second = seq;
								tapCounters->Count(cause);
							};
							const VpSkeleton::AcquireResult src = m->Acquire(VpSkeleton::kP13SourceRing, seq, VpSkeleton::AcquireForm::Gpu);
							const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(src);
							if (!src.Ok() || facts == nullptr || src.gpu.resource == nullptr)
							{
								Vpv::TapSource::Cause cause = Vpv::TapSource::Cause::AcquireFailed;
								if (src.cause == VpSkeleton::AcquireCause::ReadbackPending)
								{
									cause = Vpv::TapSource::Cause::UploadPending;
								}
								else
								{
									const std::string why = m->LastCause(VpSkeleton::kP13SourceRing);
									if (why.find("not attached") != std::string::npos)
										cause = Vpv::TapSource::Cause::UploadPending;
									else if (why.find("no early upload handoff") != std::string::npos)
										cause = Vpv::TapSource::Cause::NoRawPayload;
									else if (why.find("slot unavailable") != std::string::npos)
										cause = Vpv::TapSource::Cause::NoEarlySlot;
									else if (why.find("not offered") != std::string::npos)
										cause = Vpv::TapSource::Cause::NotInRing;
									else if (why.find("RGB") != std::string::npos)
										cause = Vpv::TapSource::Cause::FormatRgb;
									else if (why.find("unsupported") != std::string::npos)
										cause = Vpv::TapSource::Cause::FormatOther;
								}
								countOnce(cause);
								return false;
							}
							if (facts->rgb)
							{
								countOnce(Vpv::TapSource::Cause::FormatRgb);
								return false;
							}
							if (facts->fullRange)
							{
								countOnce(Vpv::TapSource::Cause::FullRange);
								return false;
							}
							const pl_tex luma = static_cast<pl_tex>(src.gpu.resource);
							if (!luma || !luma->params.format || luma->params.format->type != PL_FMT_UNORM ||
								luma->params.format->num_components != 1 || luma->params.format->component_depth[0] != 16)
							{
								countOnce(Vpv::TapSource::Cause::FormatOther);
								return false;
							}
							const int sampleDepth = facts->repr.bits.sample_depth;
							if (sampleDepth != 0 && sampleDepth != 16)
							{
								countOnce(Vpv::TapSource::Cause::FormatOther);
								return false;
							}
							const int colorDepth = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth : 10;
							const int bitShift = facts->repr.bits.bit_shift;
							if (colorDepth < 8 || colorDepth > 12 || bitShift < 0 || bitShift + colorDepth > 16)
							{
								countOnce(Vpv::TapSource::Cause::FormatOther);
								return false;
							}
							out->tex = luma;
							out->msbShift = static_cast<uint32_t>(16 - colorDepth - bitShift);
							out->dvRaw = false;
							out->sourceBits = static_cast<uint32_t>(colorDepth);
							countOnce(Vpv::TapSource::Cause::None);
							return true;
						});
					}
				}
				else
				{
					// No dispatcher: every other product (P10, P11, P12, ...) has no producer and no live fill. Declined,
					// counted. (liveFill_ wins over a dispatcher in LiveFillOf, so this is installed ONLY without one.)
					lane.SetLiveFill([this](const VpSkeleton::Node&, uint64_t, int, VpSkeleton::Header&, uint32_t) {
						liveDeclined.fetch_add(1, std::memory_order_relaxed);
						return false;
					});
				}
				// B1 (refs/126 s1.2): the one GET-OR-COMPUTE-AND-PUBLISH path, on the lane's slots and its CPU live computes (one law). Without a
				// dispatcher a GPU form is Unavailable(no GPU dispatcher), counted and on the status lines (never a consumer's private path).
				memo->SetNames(&registry);
				VpSkeleton::LaneGpuHandleOf gpuHandleOf;
				VpSkeleton::LaneVariantMatches matchesVariant;
				if (SkeletonGpuDispatcher* disp = wiring.dispatcher)
				{
					const VpSkeleton::Dims laneDims = dims;
					const void* const laneHost = host;
					// W23-SK-B1 + G1: pin the shared GpuProductTextures set in keepAlive so a concurrent Configure()
					// cannot destroy the pl_tex backing while a reader still holds the AcquireResult; wrap kP10GrainSplit
					// as a GrainSplit::Gpu::Frame (Full & Compact) so variant readers reuse the lane slot directly.
					const VpSkeleton::AnalysisLane* const lanePtr = &lane;
					gpuHandleOf = [disp, laneDims, laneHost, lanePtr](VpSkeleton::ProductId id, bool ring, int index, uint64_t fence, VpSkeleton::GpuMemoHandle* out) {
						const std::shared_ptr<const VpLaneProducts::GpuProductTextures> set = disp->SharedTexturesOf(id);
						if (!set || index < 0)
							return false;
						if (ring && lanePtr != nullptr)
						{
							if (const std::shared_ptr<VpSkeleton::LaneState> ls = lanePtr->State())
							{
								const int ni = ls->IndexOf(id);
								if (ni >= 0 && ls->graph.valid && set->RingBuffers() != size_t(ls->graph.nodes[size_t(ni)].ring))
									return false;
							}
						}
						if (id == VpSkeleton::kP10GrainSplit)
						{
							if (const VpLaneProducts::GrainSplitKernel* gk =
								dynamic_cast<const VpLaneProducts::GrainSplitKernel*>(disp->KernelOf(id)))
							{
								// H1 (G1) + P3-OPPORTUNITY-1b: when P13 facts are offered for this frame, accept either exact
								// Q6 CodeUnit parity (64/65535) or exact depth-scaled Q6 parity for uncropped 8-bit/12-bit
								// limited-range UNORM planes (still rejecting float, full-range, LSB-aligned R16, and cropped
								// letterbox frames so they fall through cleanly to GrainSplitVariantOwner::Fill).
								if (laneHost != nullptr && out->seq != 0)
								{
									const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> facts =
										Vpv::Capture::SourcePlanes::Find(laneHost, out->seq);
									if (facts)
									{
										if (facts->rgb || facts->planes <= 0 || facts->tex[0] == nullptr ||
											facts->tex[0]->params.format == nullptr)
											return false;
										const pl_tex lumaTex = facts->tex[0];
										const pl_fmt fmt = lumaTex->params.format;
										const int compDepth = fmt->component_depth[0];
										const int depth = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth
											: ((facts->repr.bits.sample_depth == 8 || (facts->repr.bits.sample_depth == 0 && fmt->type == PL_FMT_UNORM && compDepth == 8))
												? 8 : gk->SourceBits());
										const double planeCu = VpvGpu::CodeUnit(lumaTex, facts->repr.bits, depth);
										const double q6Cu = gk->CodeUnit();
										const bool exactQ6 = (planeCu == q6Cu);
										bool depthScaledQ6 = false;
										if (!exactQ6 && !facts->fullRange && fmt->type == PL_FMT_UNORM && fmt->num_components == 1)
										{
											const int sampleDepth = facts->repr.bits.sample_depth > 0 ? facts->repr.bits.sample_depth : compDepth;
											const int bitShift = facts->repr.bits.bit_shift;
											if (depth == 16 && compDepth == 16 && sampleDepth == 16 && bitShift == 0 &&
												planeCu * GrainSplit::DepthScale(16) == q6Cu)
												depthScaledQ6 = true;
											else if (depth == 12 && compDepth == 16 && sampleDepth == 16 && bitShift == 4 &&
												planeCu * GrainSplit::DepthScale(12) == q6Cu)
												depthScaledQ6 = true;
											else if (depth == 8 && compDepth == 16 && sampleDepth == 16 && bitShift == 8 &&
												planeCu * GrainSplit::DepthScale(8) == q6Cu)
												depthScaledQ6 = true;
											else if (depth == 8 && compDepth == 8 && sampleDepth == 8 && bitShift == 0)
												depthScaledQ6 = true;
											if (depthScaledQ6 &&
												std::isfinite(facts->crop.x0) && std::isfinite(facts->crop.y0) &&
												std::isfinite(facts->crop.x1) && std::isfinite(facts->crop.y1))
											{
												const int pw = lumaTex->params.w, ph = lumaTex->params.h;
												const double wf = static_cast<double>((std::max)(0, pw));
												const double hf = static_cast<double>((std::max)(0, ph));
												const double cx0 = (std::max)(0.0, (std::min)(wf, static_cast<double>((std::min)(facts->crop.x0, facts->crop.x1))));
												const double cx1 = (std::max)(0.0, (std::min)(wf, static_cast<double>((std::max)(facts->crop.x0, facts->crop.x1))));
												const double cy0 = (std::max)(0.0, (std::min)(hf, static_cast<double>((std::min)(facts->crop.y0, facts->crop.y1))));
												const double cy1 = (std::max)(0.0, (std::min)(hf, static_cast<double>((std::max)(facts->crop.y0, facts->crop.y1))));
												if (pw > 0 && ph > 0 && cx1 > cx0 && cy1 > cy0)
												{
													const int ax0 = (std::max)(0, (std::min)(pw - 1, static_cast<int>(std::floor(cx0 + 1e-6))));
													const int ay0 = (std::max)(0, (std::min)(ph - 1, static_cast<int>(std::floor(cy0 + 1e-6))));
													const int ax1 = (std::max)(ax0 + 1, (std::min)(pw, static_cast<int>(std::ceil(cx1 - 1e-6))));
													const int ay1 = (std::max)(ay0 + 1, (std::min)(ph, static_cast<int>(std::ceil(cy1 - 1e-6))));
													if (ax0 > 0 || ay0 > 0 || ax1 < pw || ay1 < ph)
														depthScaledQ6 = false;
												}
											}
										}
										if (!exactQ6 && !depthScaledQ6)
											return false;
									}
								}
								struct LaneGrainFrameHold
								{
									std::shared_ptr<const VpLaneProducts::GpuProductTextures> set;
									GrainSplit::Gpu::Frame frame;
								};
								std::shared_ptr<LaneGrainFrameHold> hold = std::make_shared<LaneGrainFrameHold>();
								hold->set = set;
								if (!gk->BuildFrame(*set, ring, index, out->seq, laneDims, &hold->frame))
									return false;
								out->resource = &hold->frame;
								out->textureSet = set.get();
								out->index = index;
								out->ringSlot = ring;
								out->fence = fence;
								out->width = uint32_t(hold->frame.w);
								out->height = uint32_t(hold->frame.h);
								out->keepAlive = hold;
								return true;
							}
						}
						const pl_tex tex = ring ? set->Ring(size_t(index), 0) : set->Live(size_t(index), 0);
						if (tex == nullptr)
							return false;
						out->resource = const_cast<void*>(static_cast<const void*>(tex));
						out->textureSet = set.get();
						out->index = index;
						out->ringSlot = ring;
						out->fence = fence;
						out->width = uint32_t(tex->params.w);
						out->height = uint32_t(tex->params.h);
						out->keepAlive = std::const_pointer_cast<void>(std::static_pointer_cast<const void>(set));
						return true;
					};
					matchesVariant = [disp, laneDims](VpSkeleton::ProductId id, VpSkeleton::VariantKey v) -> bool {
						if (id != VpSkeleton::kP10GrainSplit || laneDims.width == 0 || laneDims.height == 0)
							return false;
						const VpLaneProducts::GrainSplitKernel* gk =
							dynamic_cast<const VpLaneProducts::GrainSplitKernel*>(disp->KernelOf(id));
						if (!gk)
							return false;
						if (v.codeUnit != 8u && v.codeUnit != 10u && v.codeUnit != 12u)
							return false;
						if (v.splitLaw != VpSkeleton::kSplitLawSingle || v.planeForm == VpSkeleton::kPlaneFormRaw)
							return false;   // F34 Point 1: multi-frame splitLaw / raw planeForm never aliases single-frame LaneSlot
						if (v.range == VpSkeleton::kRangeUnstamped)
							return false;   // S7: unstamped range is visibly refused by VariantOwner, never aliases LaneSlot
						const double scale = GrainSplit::Gpu::LumaSplitScaleForHeight(int(laneDims.height));
						const VpSkeleton::VariantKey laneKey = GrainSplit::Gpu::VariantFor(
							int(laneDims.width), int(laneDims.height), scale, int(v.codeUnit));
						VpSkeleton::VariantKey vCheck = v;
						vCheck.range = laneKey.range;
						vCheck.planeForm = GrainSplit::Gpu::CanonicalPlaneForm(v.planeForm);
						return vCheck == laneKey;
					};
				}
				// L-CORE: the memo is the renderer's (it outlives this lane); off the render thread the lane's CPU products are read through
				// `leaseOf` (the host's CURRENT bundle, held for the call: never this object after it ended).
				// Defer BindLaneToMemo until Begin() finishes Configure + publishes st.bundle (BindConsumers), so an off-thread
				// reader (MotionAhead::Producer) never observes memo->LaneBound() == true while st.bundle is null / unconfigured.
				boundGpuHandleOf = std::move(gpuHandleOf);
				boundLeaseOf = std::move(leaseOf);
				boundMatchesVariant = std::move(matchesVariant);
				// L-FOCUS: the owner fill of kFocusMap (input/source_analysis/focus_map); the frame size is the lane graph's. The memo is the
				// renderer's and outlives this bundle, so a rebuilt bundle REPLACES the previous bundle's fill (explicit replacement on a graph
				// rebuild; a plain register would be refused as AlreadyRegistered and keep the old frame size). The result is kept and shown
				// (FocusMap::StatusDecision on the Fallbacks list): a refused registration is never silent (audit SHOULD 5).
				{
					FocusMap::FillConfig focus;
					focus.stats = focusStats;
					const Dims frame = dims;
					const void* const focusHost = host;
					focus.geometry = [frame](uint64_t sampleSeq, int& w, int& h) {
						w = int(frame.width);
						h = int(frame.height);
						return sampleSeq > 0 && w > 0 && h > 0;
					};
					focus.activeRect = [focusHost, frame](uint64_t sampleSeq, int& x0, int& y0, int& x1, int& y1) -> bool {
						if (focusHost == nullptr || sampleSeq == 0)
							return false;
						const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> sp =
							Vpv::Capture::SourcePlanes::Find(focusHost, sampleSeq);
						if (!sp || !std::isfinite(sp->crop.x0) || !std::isfinite(sp->crop.y0) ||
							!std::isfinite(sp->crop.x1) || !std::isfinite(sp->crop.y1))
						{
							return false;
						}
						if (!(sp->crop.x1 > sp->crop.x0 && sp->crop.y1 > sp->crop.y0))
							return false;
						const int pw = (sp->planes > 0 && sp->tex[0] != nullptr) ? sp->tex[0]->params.w : int(frame.width);
						const int ph = (sp->planes > 0 && sp->tex[0] != nullptr) ? sp->tex[0]->params.h : int(frame.height);
						if (pw <= 0 || ph <= 0)
							return false;
						const double wf = static_cast<double>(pw);
						const double hf = static_cast<double>(ph);
						const double cx0 = (std::max)(0.0, (std::min)(wf, static_cast<double>(sp->crop.x0)));
						const double cy0 = (std::max)(0.0, (std::min)(hf, static_cast<double>(sp->crop.y0)));
						const double cx1 = (std::max)(0.0, (std::min)(wf, static_cast<double>(sp->crop.x1)));
						const double cy1 = (std::max)(0.0, (std::min)(hf, static_cast<double>(sp->crop.y1)));
						if (!(cx1 > cx0 && cy1 > cy0))
							return false;
						const int ax0 = (std::max)(0, (std::min)(pw - 1, static_cast<int>(std::floor(cx0 + 1e-6))));
						const int ay0 = (std::max)(0, (std::min)(ph - 1, static_cast<int>(std::floor(cy0 + 1e-6))));
						const int ax1 = (std::max)(ax0 + 1, (std::min)(pw, static_cast<int>(std::ceil(cx1 - 1e-6))));
						const int ay1 = (std::max)(ay0 + 1, (std::min)(ph, static_cast<int>(std::ceil(cy1 - 1e-6))));
						if (!(ax1 > ax0 && ay1 > ay0))
							return false;
						x0 = ax0;
						y0 = ay0;
						x1 = ax1;
						y1 = ay1;
						return true;
					};
					focus.p2Expected = [focusHost]() -> bool {
						VpMotion::IVectorEngineDirectory* dir =
							static_cast<VpMotion::IVectorEngineDirectory*>(RendererExtension::Query(VpMotion::kVectorEngineQueryId));
						return dir != nullptr && dir->P2PairsActive(focusHost);
					};
					const VpSkeleton::SkeletonMemo::Registration r =
						memo->ReplaceOwnerFill(VpSkeleton::kFocusMap, VpSkeleton::AcquireForm::Cpu, FocusMap::kUnitPath, FocusMap::MakeOwnerFill(focus));
					focusRegistered = r == VpSkeleton::SkeletonMemo::Registration::Registered || r == VpSkeleton::SkeletonMemo::Registration::Replaced;
					focusRegistrationWhy = r == VpSkeleton::SkeletonMemo::Registration::NotOwner ? "not the catalog's owner unit"
						: r == VpSkeleton::SkeletonMemo::Registration::NotInCatalog ? "kFocusMap is not in the product catalog"
						: r == VpSkeleton::SkeletonMemo::Registration::BadDefaults ? "bad default variant"
						: r == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered ? "already registered" : "";
				}
			}

			// GF-P1 AHEAD-DECL call site (GF-P2b, gate G6 C2): the lane fills' ahead depths follow the configured consumers (external demand
			// included). The graph fingerprint leaves ConsumerDecl::aheadDepth out (a depth is not graph structure), so a change of depth alone
			// keeps the graph: the key below is what decides the rebind, not the graph. BindLane replaces the binding (laneBinds_ moves). The
			// workers call the lane's ahead sinks, which the binder reassigns: they are joined first when running (Begin restarts them).
			// Render thread. True = rebound.
		bool Bundle::BindConsumers(const std::vector<VpSkeleton::ConsumerDecl>& consumers)
			{
				std::vector<AheadKey> key;
				for (const VpSkeleton::ProductId id : lane.CpuLiveProducts())
				{
					const VpSkeleton::LaneAheadDepth d = VpSkeleton::LaneAheadDepthOf(id, 0, consumers);
					AheadKey k;
					k.id = id;
					k.depth = d.depth;
					k.asked = d.asked;
					k.by = d.by;
					key.push_back(k);
				}
				if (boundWithConsumers && key == boundAheadKey)
					return false;
				if (threads.Running())
					threads.Stop();
				VpSkeleton::BindLaneToMemo(lane, *memo, boundGpuHandleOf, boundLeaseOf, consumers, boundMatchesVariant);
				boundAheadKey = key;
				boundWithConsumers = true;
				return true;
			}
		Bundle::~Bundle()
			{
				threads.Stop();
				VpSkeleton::UnbindLaneFromMemo(lane, *memo);
			}
		VpSkeleton::Registry Bundle::MakeRegistry(const GpuWiring& w, double periodMs, unsigned queueFrames, Dims dims)
			{
				VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts(w.compactGrain, w.compactGrain, periodMs, queueFrames);
				if (w.dispatcher == nullptr)
					return reg;
				const int blockPx = RegionEvidence::BlockSizeFor(int(dims.height));
				VpSkeleton::Registry tap = VpLaneProducts::TapFormProducts(reg, blockPx);
				// A2 / F17: lane P10 uses LumaSplitScaleForHeight(h) >= 1.0 (B = BlockFor(scale) >= 16, shift 4)
				// at <=720p as well, while P11/P12 keep the 8-px (shift 3) block grid from RegionEvidence::BlockSizeFor(h).
				if (blockPx > 0 && blockPx <= 8)
				{
					std::vector<VpSkeleton::ProductDecl> decls = tap.All();
					for (VpSkeleton::ProductDecl& p : decls)
					{
						if (p.id == VpSkeleton::kP10GrainSplit)
						{
							const size_t n = p.size.termCount < p.size.terms.size() ? size_t(p.size.termCount) : p.size.terms.size();
							for (size_t i = 0; i < n; ++i)
								if (p.size.terms[i].shift == 3u)
									p.size.terms[i].shift = 4u;
						}
					}
					return VpSkeleton::Registry(std::move(decls));
				}
				return tap;
			}
		void Bundle::AddGpuJob(VpSkeleton::ProductId id, std::unique_ptr<VpLaneProducts::GpuComputeLaneJob>& slot)
			{
				const uint32_t steps = VpLaneProducts::StepsFor(id, dims);
				if (steps == 0 || !registry.Has(id))
					return;
				SkeletonGpuDispatcher* disp = wiring.dispatcher;
				const double refMs = registry.Get(id).refRenderMs;
				const double pixels = double(dims.width) * double(dims.height);
				std::function<double()> predicted = [disp, id, refMs, pixels]() {
					const double derived = refMs * (pixels / VpSkeleton::kReferencePixels) * kGpuPredictSafety;
					const double measured = disp->MeasuredMs(id);
					return measured > derived ? measured : derived;
				};
				slot.reset(new VpLaneProducts::GpuComputeLaneJob(VpLaneProducts::GpuComputeLaneJob::FixedStepsTag(), id, disp,
					std::move(predicted), steps));
				// A product the dispatcher could not allocate (refused: shown) or has not allocated yet declines its lane job
				// instead of failing every chunk (P12 adds its own gate below).
				slot->SetBeginGate([disp, id](const VpSkeleton::LaneJobContext&) { return disp->Available(id); });
				lane.RegisterProducer(slot.get());
			}

		namespace
		{
			// U7 v2 (U7-accuracy): the scene sequence judge over the lane's P4 records, under st.sceneMutex. Render thread: ReadOf (a peek,
			// never a compute). Off the render thread (15c-code: the LED look-ahead walk asks SceneOf there) ReadOf would race the lane's
			// render-thread state, so the record comes from the memo, which off the render thread serves the lane's PUBLISHED bytes (Acquire
			// G2 a') and never runs the lane's render-thread compute.
			// (kScenePrimeFrames = 8 is imported from SceneRecordReader.h via SkeletonModuleInternal.h.)
			using SceneSlot = HostState::SceneVerdictSlot;

			bool ReadP4(Bundle& b, uint64_t seq, VpLaneProducts::SourceStatsRecord* out)
			{
				if (seq == 0)
					return false;
				if (b.memo && !b.memo->OnRenderThread())
				{
					// MUST-9: a PEEK of the lane's published bytes through its lease (the binder's copyPublished pattern,
					// SkeletonAcquireLane.h), never the memo's Acquire: a miss here is a normal look-ahead miss, and an Acquire would set
					// the memo's lastCause_ (a false "skeleton acquire p4_source_stats" Fallbacks entry) and count a failure.
					const VpSkeleton::LaneLease lease = b.lane.Lease(VpSkeleton::kP4SourceStats);
					if (!lease.Valid() || lease.bytes == nullptr || lease.bytes->Bytes() != VpLaneProducts::kStatsBytes)
						return false;
					if (lease.indicator != nullptr && lease.indicator->HandedOver())
						return false;
					// W6-CARBON MED-2: retry up to 3 times on PublishedRead::Recycled into a stack temporary so *out
					// is never clobbered with torn bytes across concurrent ring recycle.
					for (int attempt = 0; attempt < 3; ++attempt)
					{
						VpLaneProducts::SourceStatsRecord tmp{};
						bool decoded = false;
						const VpSkeleton::PublishedRead pr = VpSkeleton::ReadPublishedBytes(lease, VpSkeleton::kP4SourceStats, seq,
							VpLaneProducts::kStatsBytes, [&tmp, &decoded](const auto* bytes, size_t n) {   // the P4 stats record's bytes (not a pixel buffer)
								decoded = VpLaneProducts::ReadSourceStats(bytes, n, &tmp);
							});
						if (pr == VpSkeleton::PublishedRead::Copied && decoded)
						{
							*out = tmp;
							return true;
						}
						if (pr != VpSkeleton::PublishedRead::Recycled)
							break;
					}
					if (lease.indicator != nullptr && lease.indicator->HandedOver())
						return false;
					const VpSkeleton::SlotSet* set = lease.table->Find(VpSkeleton::kP4SourceStats);
					if (set == nullptr || VpSkeleton::SlotBlocksCarried(*set, seq))
						return false;
					std::array<uint8_t, VpLaneProducts::kStatsBytes> carried{};
					const auto carriedCache = b.lane.CarriedCpu();
					VpLaneProducts::SourceStatsRecord tmp{};
					if (carriedCache && carriedCache->CopyTo(VpSkeleton::kP4SourceStats, seq,
						carried.data(), carried.size(), lease.indicator)
						&& VpLaneProducts::ReadSourceStats(carried.data(), carried.size(), &tmp))
					{
						*out = tmp;
						return true;
					}
					return false;
				}
				const AnalysisLane::PinnedProductRead pr = b.lane.ReadAndPinOf(VpSkeleton::kP4SourceStats, seq);
				if (pr.read.cpu != nullptr)
					return VpLaneProducts::ReadSourceStats(pr.read.cpu, pr.read.cpuBytes, out);
				// C5-SKREDS: an ahead frame the lane could not make in its slots was made by P4's owner fill in the memo's own spot (the
				// SceneFactsFor Acquire): a PEEK of that publication (SkeletonMemo::CopyPublished: no compute, no cause, nothing counted).
				if (!b.memo)
					return false;
				std::array<uint8_t, VpLaneProducts::kStatsBytes> record{};   // POD1-M7: stack buffer (zero per-frame heap alloc)
				return b.memo->CopyPublished(VpSkeleton::kP4SourceStats, seq, record.data(), record.size())
					&& VpLaneProducts::ReadSourceStats(record.data(), record.size(), out);
			}

			// FNV-1a over the record's histogram, cells and counts: a frame number reused for another picture (a seek) is seen.
			uint64_t RecordPrint(const VpLaneProducts::SourceStatsRecord& r)
			{
				uint64_t h = 1469598103934665603ull;
				const auto mix = [&h](uint32_t v) { h ^= v; h *= 1099511628211ull; };
				for (uint32_t v : r.hist)
					mix(v);
				for (uint32_t v : r.cells)
					mix(v);
				mix(r.gridFound);
				mix(r.pixelCount);
				return h;
			}

			// Extends RecordPrint with scalar luma summary fields used by ClassifyEvents / FoldFadeRun so cached pair-law
			// entries in SceneRunEntry never alias synthetic or rescaled records.
			uint64_t PairRecordPrint(const VpLaneProducts::SourceStatsRecord& r)
			{
				uint64_t h = RecordPrint(r);
				const auto mix = [&h](uint32_t v) { h ^= v; h *= 1099511628211ull; };
				mix(r.mean);
				mix(r.p01);
				mix(r.p99);
				mix(r.rectFound);
				mix(r.rectX0);
				mix(r.rectY0);
				mix(r.rectX1);
				mix(r.rectY1);
				return h;
			}

			VpUnit::CutFadeJudge::FadeRun SceneRunBefore(HostState& st, Bundle& b, uint64_t seq,
				const VpLaneProducts::SourceStatsRecord& prev, bool ahead);

			struct ScenePairResolverCtx
			{
				HostState* st = nullptr;
				Bundle* bundle = nullptr;
				uint64_t seq = 0;
				const VpLaneProducts::EventSignals* seqPairEvents = nullptr;
				bool ahead = false;
			};

			// Single-U7 resolver for CutTracker fade/gridless fallback steps: reuses the caller's already-computed
			// pair events for `seq` or a cached SceneRunEntry (render/ahead ring); on a genuine cache miss (e.g.
			// curSeq == seq + 1 or a re-prime pair), attributes the one U7 ClassifyEvents call to `curSeq` and
			// populates the run ring so a subsequent SceneFactsFor(curSeq) hits the cache instead of recomputing.
			// Lock order: caller holds st.sceneMutex; acquires st.sceneRunMutex (never inverted).
			VpUnit::CutFadeJudge::EventSignals ResolveScenePairEvents(
				void* ctxPtr,
				uint64_t prevSeq,
				const VpUnit::SourceStats::Record& prevRec,
				uint64_t curSeq,
				const VpUnit::SourceStats::Record& curRec)
			{
				const ScenePairResolverCtx* const ctx = static_cast<const ScenePairResolverCtx*>(ctxPtr);
				const bool contiguous = (prevSeq + 1u == curSeq);
				const uint64_t nonContiguousSpan = contiguous ? 0u : (curSeq > prevSeq ? (curSeq - prevSeq) : 1u);
				if (contiguous && ctx != nullptr && ctx->seqPairEvents != nullptr && curSeq == ctx->seq)
					return *ctx->seqPairEvents;
				if (ctx == nullptr || ctx->st == nullptr)
				{
					const ::ComputeOnce::FrameScope pairScope(static_cast<int64_t>(curSeq), "scene", 3);
					return VpUnit::CutFadeJudge::ClassifyEvents(prevRec, curRec, false, false, nullptr, nonContiguousSpan);
				}
				std::lock_guard<std::mutex> runLock(ctx->st->sceneRunMutex);
				const uint64_t prevPrint = PairRecordPrint(prevRec);
				const uint64_t curPrint = PairRecordPrint(curRec);
				if (contiguous)
				{
					const HostState::SceneRunEntry* const rings[2] = { ctx->st->sceneRuns, ctx->st->sceneRunsAhead };
					for (const HostState::SceneRunEntry* ring : rings)
					{
						const HostState::SceneRunEntry& en = ring[static_cast<size_t>(curSeq % kSceneRunRing)];
						if (en.seq == curSeq && en.hasPair && en.prevPrint == prevPrint && en.curPrint == curPrint)
							return en.rawPairEvents;
					}
				}
				const ::ComputeOnce::FrameScope pairScope(static_cast<int64_t>(curSeq), "scene", 3);
				VpUnit::CutFadeJudge::AlignedPairCache cache;
				const VpLaneProducts::EventSignals rawE =
					VpUnit::CutFadeJudge::ClassifyEvents(prevRec, curRec, false, false, &cache, nonContiguousSpan);
				if (contiguous && ctx->bundle != nullptr)
				{
					const bool storeAhead = ctx->ahead || curSeq > ctx->seq;
					VpUnit::CutFadeJudge::FadeRun run = SceneRunBefore(*ctx->st, *ctx->bundle, curSeq, prevRec, storeAhead);
					double runKeep = 1.0;
					const bool runFade = VpUnit::CutFadeJudge::FoldFadeRun(prevRec, curRec, rawE, run, &runKeep, &cache);
					const double fadeKeep = VpUnit::CutFadeJudge::FrameFadeKeep(prevRec, curRec, rawE.fade, runFade, runKeep);
					VpLaneProducts::EventSignals foldedE = rawE;
					foldedE.fade = runFade || rawE.fade;
					HostState::SceneRunEntry& kept =
						(storeAhead ? ctx->st->sceneRunsAhead : ctx->st->sceneRuns)[static_cast<size_t>(curSeq % kSceneRunRing)];
					if (kept.seq <= curSeq)
					{
						kept.seq = curSeq;
						kept.hasPair = true;
						kept.prevPrint = prevPrint;
						kept.curPrint = curPrint;
						kept.events = foldedE;
						kept.rawPairEvents = rawE;
						kept.fadeKeep = fadeKeep;
						kept.run = run;
					}
				}
				return rawE;
			}

			// Pushes frame `s` into the tracker; the confirmed verdict it returns for the frame before goes into that frame's slot and onto
			// `done` (the caller rewrites those Vp groups in the store).
			void PushScene(HostState& st, uint64_t s, const VpLaneProducts::SourceStatsRecord& r, uint64_t print, std::vector<uint64_t>* done,
				const VpLaneProducts::EventSignals* precomputedPairEvents = nullptr,
				ScenePairResolverCtx* resolverCtx = nullptr)
			{
				const VpUnit::CutFadeJudge::CutVerdict v = st.sceneTracker->Push(
					s, r, precomputedPairEvents,
					resolverCtx != nullptr ? &ResolveScenePairEvents : nullptr,
					resolverCtx);
				if (v.known && !v.gridLaw && !v.partStart)
					st.sceneNoGrid.fetch_add(1, std::memory_order_relaxed);   // shown: "Skeleton scene:" and skeleton_scene_no_grid
				if (v.known)
				{
					SceneSlot& d = st.sceneVerdicts[v.seq % HostState::kSceneVerdicts];
					if (d.used && d.seq == v.seq)
					{
						if (d.provisionalCut && !v.cut)
							st.sceneProvisionalCutWithdrawn.fetch_add(1, std::memory_order_relaxed);
						d.provisionalCut = false;   // counted exactly once, store-on or store-off
						d.v = v;
						if (done)
							done->push_back(v.seq);
					}
				}
				SceneSlot& n = st.sceneVerdicts[s % HostState::kSceneVerdicts];
				const bool samePicture = n.used && n.seq == s && n.print == print;
				n.deliveredOwn = samePicture && n.deliveredOwn;   // the same picture again keeps its delivery
				n.deliveredLate = samePicture && n.deliveredLate;
				n.carriesLate = samePicture && n.carriesLate;
				n.deliveredFadeOwn = samePicture && n.deliveredFadeOwn;
				n.deliveredFadeLate = samePicture && n.deliveredFadeLate;
				n.carriesFadeLate = samePicture && n.carriesFadeLate;
				n.provisionalCut = false;
				n.used = true;
				n.seq = s;
				n.print = print;
				n.v = VpUnit::CutFadeJudge::CutVerdict();
				st.sceneTrackerPrimed = true;
				st.sceneTrackerNewest = s;
				st.sceneTrackerNewestPrint = print;
			}

			// An older frame than the tracker holds (and no kept verdict): judged on a tracker of its own, the renderer's stays where it is.
			VpUnit::CutFadeJudge::CutVerdict JudgeSceneApart(Bundle& b, uint64_t seq,
				const VpLaneProducts::EventSignals* seqPairEvents = nullptr,
				ScenePairResolverCtx* resolverCtx = nullptr)
			{
				std::unique_ptr<VpUnit::CutFadeJudge::CutTracker> t(new VpUnit::CutFadeJudge::CutTracker());
				t->Reset();
				VpUnit::CutFadeJudge::CutVerdict out;
				bool lastWasSeq = false;
				VpLaneProducts::SourceStatsRecord r;
				for (uint64_t s = seq > kScenePrimeFrames ? seq - kScenePrimeFrames : 1; s <= seq + 1; ++s)
				{
					if (!ReadP4(b, s, &r))
						continue;
					const VpUnit::CutFadeJudge::CutVerdict v = t->Push(
						s, r,
						s == seq ? seqPairEvents : nullptr,
						resolverCtx != nullptr ? &ResolveScenePairEvents : nullptr,
						resolverCtx);
					if (v.known && v.seq == seq)
						out = v;
					lastWasSeq = s == seq;
				}
				if (!out.known && lastWasSeq)
					out = t->Provisional(
						resolverCtx != nullptr ? &ResolveScenePairEvents : nullptr,
						resolverCtx);
				return out;
			}

			// The sequence verdict of `seq` (known = false: its record is not readable). Feeds the renderer's tracker up to `seq` (contiguous
			// extension, else a re-prime from seq - 8) and one frame past it when frame seq + 1 is readable, so the verdict is confirmed; else
			// it is provisional (judged without its successor) and counted. `done` gets the frames whose confirmed verdict arrived now.
			// Caller holds st.sceneMutex.
			VpUnit::CutFadeJudge::CutVerdict SceneVerdictLocked(HostState& st, Bundle& b, uint64_t seq, std::vector<uint64_t>* done,
				const VpLaneProducts::EventSignals* seqPairEvents = nullptr, bool ahead = false)
			{
				VpLaneProducts::SourceStatsRecord rec;
				if (!ReadP4(b, seq, &rec))
					return VpUnit::CutFadeJudge::CutVerdict();
				const uint64_t print = RecordPrint(rec);
				SceneSlot& own = st.sceneVerdicts[seq % HostState::kSceneVerdicts];
				const bool ownSame = own.used && own.seq == seq && own.print == print;
				if (ownSame && own.v.known && own.v.confirmed)
					return own.v;   // judged before with the same record
				if (!st.sceneTracker)
					st.sceneTracker.reset(new VpUnit::CutFadeJudge::CutTracker());
				ScenePairResolverCtx resolverCtx;
				resolverCtx.st = &st;
				resolverCtx.bundle = &b;
				resolverCtx.seq = seq;
				resolverCtx.seqPairEvents = seqPairEvents;
				resolverCtx.ahead = ahead;
				bool reprime = true;
				if (st.sceneTrackerPrimed)
				{
					if (seq < st.sceneTrackerNewest)
					{
						if (!(own.used && own.seq == seq))
							return JudgeSceneApart(b, seq, seqPairEvents, &resolverCtx);
						// else: the same frame number holds another record (a seek renumbered): start over at `seq`
					}
					else if (seq - st.sceneTrackerNewest <= kScenePrimeFrames)
					{
						VpLaneProducts::SourceStatsRecord last;
						reprime = !(ReadP4(b, st.sceneTrackerNewest, &last) && RecordPrint(last) == st.sceneTrackerNewestPrint);
					}
				}
				VpLaneProducts::SourceStatsRecord r;
				if (reprime)
				{
					st.sceneTracker->Reset();
					st.sceneTrackerPrimed = false;
					st.sceneReprimes.fetch_add(1, std::memory_order_relaxed);
					for (uint64_t s = seq > kScenePrimeFrames ? seq - kScenePrimeFrames : 1; s < seq; ++s)
						if (ReadP4(b, s, &r))
							PushScene(st, s, r, RecordPrint(r), done, nullptr, &resolverCtx);
				}
				else
				{
					for (uint64_t s = st.sceneTrackerNewest + 1; s < seq; ++s)
						if (ReadP4(b, s, &r))
							PushScene(st, s, r, RecordPrint(r), done, nullptr, &resolverCtx);   // an unreadable frame between ends the part (the tracker's rule)
				}
				if (!st.sceneTrackerPrimed || st.sceneTrackerNewest != seq)
					PushScene(st, seq, rec, print, done, seqPairEvents, &resolverCtx);
				if (ReadP4(b, seq + 1, &r))
					PushScene(st, seq + 1, r, RecordPrint(r), done, nullptr, &resolverCtx);
				SceneSlot& mine = st.sceneVerdicts[seq % HostState::kSceneVerdicts];
				if (mine.used && mine.seq == seq && mine.v.known && mine.v.confirmed)
				{
					st.sceneConfirmed.fetch_add(1, std::memory_order_relaxed);
					return mine.v;
				}
				// seq is the tracker's pending frame (seq + 1 was not readable): judged without its successor.
				const VpUnit::CutFadeJudge::CutVerdict v = st.sceneTracker->Provisional(&ResolveScenePairEvents, &resolverCtx);
				mine.used = true;
				mine.seq = seq;
				mine.print = print;
				mine.v = v;
				mine.provisionalCut = v.cut;
				st.sceneProvisional.fetch_add(1, std::memory_order_relaxed);
				return v;
			}

			// Takes the pending views of `st` and gives the ones that fit `b` to its lane. Any thread (the
			// pending mutex serialises); frames of another size are not analysed (counted as evicted).
		}

			void DrainPending(HostState& st, Bundle& b)
			{
				std::vector<SourceFrameView> take;
				{
					std::lock_guard<std::mutex> lock(st.pendingMutex);
					take.assign(st.pending.begin(), st.pending.end());
					st.pending.clear();
				}
				for (const SourceFrameView& v : take)
				{
					if (v.width == b.dims.width && v.height == b.dims.height)
						b.lane.OnSourceFrame(v);
					else
						st.pendingEvicted.fetch_add(1, std::memory_order_relaxed);
				}
			}

			// The tap sink (frame-analysis worker thread).
			void OnSource(HostState& st, const SourceFrameView& v)
			{
				st.srcW.store(v.width, std::memory_order_relaxed);
				st.srcH.store(v.height, std::memory_order_relaxed);
				st.srcFrames.fetch_add(1, std::memory_order_relaxed);
				std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
				if (b && b->dims.width == v.width && b->dims.height == v.height)
				{
					b->lane.OnSourceFrame(v);
					return;
				}
				{
					std::lock_guard<std::mutex> lock(st.pendingMutex);
					st.pending.push_back(v);
					while (st.pending.size() > kPendingViews)
					{
						st.pending.pop_front();
						st.pendingEvicted.fetch_add(1, std::memory_order_relaxed);
					}
				}
				// The render thread may have published the bundle between the two steps: do not strand the view.
				b = std::atomic_load(&st.bundle);
				if (b && b->dims.width == v.width && b->dims.height == v.height)
					DrainPending(st, *b);
			}

			std::string Dimensions(Dims d) { return std::to_string(d.width) + "x" + std::to_string(d.height); }

			// Stops and drops the lane bundle (joins its threads first). Lifecycle / render thread.
			// When preserveCpuCarry is true (live dispatcher mode/storage rebuild with gpuAlive), retains `old` in
			// st.pendingCarryBundle (threads stopped, GPU pointers cleared) so the next Begin() seeds pure CPU carry.
			void StopBundle(HostState& st, bool preserveCpuCarry)
			{
				// Snapshot discontinuity done-count BEFORE gen-count (and memo epoch BEFORE removing st.bundle) so both
				// already-in-flight (savedDiscGen != savedDiscDone) and subsequently-started OnQueue / resync-era callbacks are caught.
				const uint64_t savedDiscDone = st.queueDiscontinuityDone.load(std::memory_order_acquire);
				const uint64_t savedDiscGen = st.queueDiscontinuityGen.load(std::memory_order_acquire);
				const std::shared_ptr<Bundle> curBefore = std::atomic_load(&st.bundle);
				const uint64_t savedEpoch = (curBefore && curBefore->memo) ? curBefore->memo->Epoch() : 0u;
				std::shared_ptr<Bundle> old = std::atomic_exchange(&st.bundle, std::shared_ptr<Bundle>());
				const bool canPreserve = preserveCpuCarry && old && old == curBefore && savedDiscGen == savedDiscDone;
				if (old)
				{
					old->threads.Stop();   // joined here first: the workers call the lane's ahead sinks, so nothing may reassign them yet
					st.oldBundleJobsJoined = true;
					// Clear dispatcher lane/P13 pointers BEFORE destroying `old` so dispatcher->m_lane never dangles.
					if (st.dispatcher)
					{
						st.dispatcher->SetLane(nullptr);
						st.dispatcher->SetP13Lookup(nullptr);
					}
					VpSkeleton::UnbindLaneFromMemo(old->lane, *old->memo);   // L-CORE: on the render thread, after the join
					if (canPreserve)
					{
						old->lane.SetGpuDispatcher(nullptr);
						old->wiring.dispatcher = nullptr;
						old->boundGpuHandleOf = {};
						old->boundMatchesVariant = {};
						if (old->job12)
						{
							old->job12->SetBeginGate({});
							old->job12->SetDeferGate({});
						}
						st.pendingCarryEpoch.store(savedEpoch, std::memory_order_release);
						st.pendingCarryDiscGen.store(savedDiscGen, std::memory_order_release);
						std::atomic_store(&st.pendingCarryBundle, old);
						std::atomic_thread_fence(std::memory_order_seq_cst);
						if (st.queueDiscontinuityGen.load(std::memory_order_acquire) != savedDiscGen
							|| st.queueDiscontinuityDone.load(std::memory_order_acquire) != savedDiscDone
							|| (old->memo && old->memo->Epoch() != savedEpoch))
						{
							st.pendingCarryEpoch.store(0u, std::memory_order_release);
							st.pendingCarryDiscGen.store(0u, std::memory_order_release);
							if (const std::shared_ptr<Bundle> stale = std::atomic_exchange(&st.pendingCarryBundle, std::shared_ptr<Bundle>()))
								stale->lane.ClearCarried();
						}
					}
					else
					{
						old->lane.ClearCarried();
					}
				}
				if (!canPreserve)
				{
					st.pendingCarryEpoch.store(0u, std::memory_order_release);
					st.pendingCarryDiscGen.store(0u, std::memory_order_release);
					if (const std::shared_ptr<Bundle> stale = std::atomic_exchange(&st.pendingCarryBundle, std::shared_ptr<Bundle>()))
						stale->lane.ClearCarried();
				}
			}

			// Destroys the GPU dispatcher (and everything it allocated). The bundle (whose lane and jobs point at it) goes first.
			void ReleaseDispatcher(HostState& st, bool gpuAlive, bool preserveCpuCarry)
			{
				if (!st.dispatcher)
				{
					if (!preserveCpuCarry || !gpuAlive)
					{
						st.pendingCarryEpoch.store(0u, std::memory_order_release);
						st.pendingCarryDiscGen.store(0u, std::memory_order_release);
						if (const std::shared_ptr<Bundle> stale = std::atomic_exchange(&st.pendingCarryBundle, std::shared_ptr<Bundle>()))
							stale->lane.ClearCarried();
					}
					return;
				}
				StopBundle(st, preserveCpuCarry && gpuAlive);
				if (gpuAlive)
					st.dispatcher->Release();
				else
					st.dispatcher->Abandon();   // the renderer's device died without GpuReleased: no libplacebo call may touch it
				st.dispatcher.reset();
				st.dispatcherGpu = nullptr;
				st.entranceLiveDriven.store(false, std::memory_order_release);
				st.haveDisplayFacts = false;
			}

			// 70b G5: the dispatcher exists only while the lane is wanted AND mode == on AND a pl_gpu was given. Shadow, Off,
			// the Original pathway and "no render device" never construct one (no GPU call at all). A changed pl_gpu or
			// storage choice rebuilds it (kernels carry the storage) and drops the lane bundle that points at the old one.
			void UpdateDispatcher(HostState& st)
			{
				// 15c-c8 + W23-4p: a CPU-only raised lane (e.g. LED drive) creates no GPU dispatcher; a raising consumer that
				// requests GPU products (P10/P11/P12, e.g. dither_need = auto) raises the dispatcher on demand.
				const bool want = st.settings.lane.mode == LaneSettings::Mode::On && st.gpu != nullptr &&
					(st.laneRaise.empty() || st.raisedWantsGpu);
				const GrainSplit::Storage storage = RequestedStorage(st.settings);
				if (!want)
				{
					const bool gpuAlive = !st.dispatcher || (st.dispatcherGpu == st.gpu);
					ReleaseDispatcher(st, gpuAlive, /*preserveCpuCarry=*/gpuAlive);
					return;
				}
				if (st.dispatcher && st.dispatcherGpu == st.gpu && st.dispatcherStorage == storage)
					return;
				const bool sameDevice = (st.dispatcherGpu == st.gpu);
				ReleaseDispatcher(st, sameDevice, /*preserveCpuCarry=*/sameDevice);   // another pl_gpu: the old device is gone
				std::unique_ptr<SkeletonGpuDispatcher> d(new SkeletonGpuDispatcher(st.gpu));
				DispatchersCreated().fetch_add(1, std::memory_order_relaxed);
				if (!d->Valid())
					return;   // no usable dispatch on this device: shown as "no render device"
				d->BindHost(st.host);
				VpLaneProducts::GrainSplitKernel* grain = new VpLaneProducts::GrainSplitKernel(storage);
				st.dispatcherCompact = grain->Granted() == GrainSplit::Storage::Compact;
				d->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(grain));
				VpLaneProducts::RegionStatsKernel* region = new VpLaneProducts::RegionStatsKernel();
				region->BindHost(st.host);
				d->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(region));
				VpLaneProducts::LightLevelKernel* light = new VpLaneProducts::LightLevelKernel();
				const void* const lightHost = st.host;
				// F184: wire P12 one-pole cut reset to the shared U7 scene verdict (with store fallback).
				light->SetCutQuery([lightHost](uint64_t /*epoch*/, uint64_t seq) -> bool {
					if (const IExternalDemand* dem = Demand())
					{
						const SceneAnswer a = dem->SceneOf(lightHost, seq);
						if (a.known)
							return a.cut || (a.confirmed && a.cutHere);
					}
					bool cut = false;
					return VpSkeleton::SceneRecordReader::CutOfForOwner(lightHost, seq, cut) && cut;
				});
				d->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(light));
				st.dispatcher = std::move(d);
				st.dispatcherGpu = st.gpu;
				st.dispatcherStorage = storage;
			}

			constexpr size_t kUnjudgedRing = 32;
			std::atomic<uint64_t>& ScenePairsUnjudged() { static std::atomic<uint64_t> n{ 0 }; return n; }
			std::atomic<uint64_t>& ScenePairsAcrossLateCut() { static std::atomic<uint64_t> n{ 0 }; return n; }
			std::atomic<uint64_t>* UnjudgedRing()
			{
				static std::atomic<uint64_t> ring[kUnjudgedRing];   // static storage: zero-initialised (0 = no frame)
				return ring;
			}
			// A frame's verdict was just CONFIRMED as a cut (any thread): counts the pairs into it the veto passed before.
			void NoteConfirmedCut(uint64_t seq)
			{
				if (seq == 0)
					return;
				uint64_t expected = seq;
				if (UnjudgedRing()[seq % kUnjudgedRing].compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
					ScenePairsAcrossLateCut().fetch_add(1, std::memory_order_relaxed);
			}
			bool ConfirmedCutInStore(FrameAnalysis::Store* store, uint64_t seq)
			{
				if (store == nullptr)
					return false;
				FrameAnalysis::Scene s;
				const bool judged = store->PeekScene(seq, s) && s.confirmed;
				if (!judged && store->Enabled())
				{
					ScenePairsUnjudged().fetch_add(1, std::memory_order_relaxed);
					UnjudgedRing()[seq % kUnjudgedRing].store(seq, std::memory_order_release);
				}
				return judged && s.cutHere;
			}
			bool ConfirmedCutAt(uint64_t seq)
			{
				return ConfirmedCutInStore(VpFrameAnalysis::SourceFrameTap::SingleStore(), seq);
			}
			bool ConfirmedCutAtHost(const void* host, uint64_t seq)
			{
				return ConfirmedCutInStore(VpFrameAnalysis::SourceFrameTap::StoreFor(host), seq);
			}
			// Why the cut veto cannot work for renderer `host` (On = it works): its store is off, or only the legacy single-store
			// seam is active with >1 renderer, or no seam is bound. Evaluated as an enum before Refresh()'s `due` check (K#10).
			SceneVetoCode SceneVetoOffCode(const void* host)
			{
				FrameAnalysis::Store* own = VpFrameAnalysis::SourceFrameTap::StoreFor(host);
				if (own == nullptr)
					return SceneVetoCode::On;
				if (!own->Enabled())
					return SceneVetoCode::StoreOff;
				const bool hostSeam = MotionValidity::State::ConfirmedCutHostReader().load(std::memory_order_acquire) == &ConfirmedCutAtHost;
				if (!hostSeam && VpFrameAnalysis::SourceFrameTap::SingleStore() != own)
					return SceneVetoCode::MultiRenderer;
				if (!hostSeam && MotionValidity::State::ConfirmedCutReader().load(std::memory_order_acquire) != &ConfirmedCutAt)
					return SceneVetoCode::SeamUnbound;
				return SceneVetoCode::On;
			}
			const char* SceneVetoOffText(SceneVetoCode code)
			{
				switch (code)
				{
				case SceneVetoCode::StoreOff: return "frame-analysis store idle (no active consumer demand)";
				case SceneVetoCode::MultiRenderer: return "more than one renderer (the scene seam carries no renderer key)";
				case SceneVetoCode::SeamUnbound: return "scene seam not bound to the skeleton";
				case SceneVetoCode::On:
				default: return "";
				}
			}
			// Live skeleton modules: the seam is cleared when the last one goes (it is ours only while one lives).
			std::atomic<int>& SceneSeamUsers()
			{
				static std::atomic<int> users{ 0 };
				return users;
			}

		SkeletonModule::SkeletonModule(Skeleton::ConfigLoader loader, std::function<uint64_t()> nowUs)
			: loader_(std::move(loader)), nowUs_(nowUs ? std::move(nowUs) : std::function<uint64_t()>(SteadyUs))
		{
			// FP3: the frame-role producers of every new lane come from the quality_pattern factory by default.
			SetQualityPatternProducerFactory(QualityPattern::DefaultProducerFactory());
			// P16: the coding evidence hub finds a host's memo through the module's per-renderer memo (L-CORE MemoFor). The token lets
			// the destructor clear only its own installation; the hub calls the lambda under a lock the clear waits on (no call after ~).
			codingProviderToken_ = VpUnit::CodingEvidence::Hub::Instance().SetMemoProvider([this](const void* host) -> std::shared_ptr<VpSkeleton::SkeletonMemo> {
				return MemoFor(host, 0).memo;
			});
			// P16 kCodingEvidence owner fill (CPU per-tile form; lead8/iface-P16.md): the one measure of the source picture's coding, module-wide
			// (installed in every renderer's memo). keepFrames covers the monitor's worker latency (derived, SourceResolutionMonitor).
			RegisterOwnerFill(VpSkeleton::kCodingEvidence, VpSkeleton::AcquireForm::Cpu, VpUnit::CodingEvidence::kUnitPath,
				VpUnit::CodingEvidence::MakeOwnerFill(VpUnit::CodingEvidence::Hub::Instance(),
					static_cast<uint8_t>(SourceResolutionMonitor::Monitor::kLatencyFrames)));
			// G4 / P-09: fused GPU P11+P16 coding-evidence owner fill (cross-publishes with P11, 1 GPU pass in either Acquire order).
			RegisterOwnerFill(VpSkeleton::kCodingEvidence, VpSkeleton::AcquireForm::Gpu, VpUnit::CodingEvidence::kUnitPath,
				VpUnit::CodingEvidence::MakeGpuOwnerFill());
			SceneSeamUsers().fetch_add(1, std::memory_order_acq_rel);
			MotionValidity::State::ConfirmedCutReader().store(&ConfirmedCutAt, std::memory_order_release);
			MotionValidity::State::ConfirmedCutHostReader().store(&ConfirmedCutAtHost, std::memory_order_release);
		}

		constexpr size_t P2LaneFeed::kPendingCap;

		// QKP slice B: the lane lead's min-window over one host's CollectAhead samples (one copy: the lane host and the memo-only host both use it).

			uint8_t LowestLeadSample(std::mutex& m, std::deque<Vpv::Skeleton::HostState::LeadSample>& window, uint64_t now, uint8_t size)
			{
				const uint64_t windowUs = static_cast<uint64_t>(VpSkeleton::kLeadWindowSeconds * 1e6);
				uint8_t lowest = size;
				std::lock_guard<std::mutex> lock(m);
				window.push_back(Vpv::Skeleton::HostState::LeadSample{ now, size });
				while (window.size() > 1 && window.front().us + windowUs < now)
					window.pop_front();
				for (const Vpv::Skeleton::HostState::LeadSample& smp : window)
					lowest = (std::min)(lowest, smp.size);
				return lowest;
			}

			void AttachMemoGpu(MemoHost& mh, const void* gpu)
			{
				if (gpu == nullptr || (mh.gpuDevice && mh.gpuDevice->OwnerGpu() == gpu))
					return;
				if (mh.gpuDevice)
					DetachMemoGpu(mh, false);
				mh.gpuDevice = std::make_shared<OwnerGpuDevice>(static_cast<pl_gpu>(gpu));
				mh.memo->SetGpuDevice(mh.gpuDevice.get());
				// GF-P2b MUST-3 (GV AMEND, attach side; the binder side is GF-P1 d0f2cbee3): a bound lane's binder set the presence from
				// lane dispatcher || device at bind time, and PlanNoLaneGpu skips a lane-bound memo, so a device attached after the bind
				// re-asserts it here (a shadow / raised lane has no dispatcher, yet the device serves the non-view GPU owner fills).
				if (mh.memo->LaneBound())
					mh.memo->SetGpuDispatcherPresent(true);
			}
			// The device goes: the memo stops handing the context out, releases every GPU spot (their textures go back to the device),
			// then the device destroys them (alive) or forgets them (died). `laneGpuDispatcher`: the bound lane has its own GPU dispatcher.
			void DetachMemoGpu(MemoHost& mh, bool gpuAlive, bool laneGpuDispatcher)
			{
				if (!mh.gpuDevice)
				{
					mh.memo->ReleaseGpuSpots();
					return;
				}
				mh.memo->SetGpuDevice(nullptr);
				// GF-P2b MUST-3 (detach side): while a lane is bound the presence is the lane's dispatcher only once the device is gone (the
				// binder's rule, lane dispatcher || device); a memo without a lane is re-planned by PlanNoLaneGpu (pl_gpu known).
				if (mh.memo->LaneBound())
					mh.memo->SetGpuDispatcherPresent(laneGpuDispatcher);
				if (!gpuAlive)
					mh.gpuDevice->Abandon();
				mh.memo->ReleaseGpuSpots();
				if (gpuAlive)
					mh.gpuDevice->Release();
				// Audit S1: what a reader still pins is forgotten (not destroyed through a device that is going): counted and shown.
				const OwnerGpuDevice::Stats left = mh.gpuDevice->GetStats();
				if (left.live != 0)
				{
					mh.memo->NoteGpuForgotten(left.live, left.liveBytes);
					DebugLog::Log("Skeleton: %llu owner GPU texture(s) (%llu bytes) still pinned when the GPU device went: left to its teardown",
						static_cast<unsigned long long>(left.live), static_cast<unsigned long long>(left.liveBytes));
				}
				mh.gpuDevice.reset();
			}

		SkeletonModule::~SkeletonModule()
		{
			// First, before any member goes: returns only when no provider call into this module is running; a newer module's provider stays.
			VpUnit::CodingEvidence::Hub::Instance().ClearMemoProvider(codingProviderToken_);
			UnregisterOwnerFill(VpSkeleton::kCodingEvidence, VpSkeleton::AcquireForm::Cpu, VpUnit::CodingEvidence::kUnitPath);
			UnregisterOwnerFill(VpSkeleton::kCodingEvidence, VpSkeleton::AcquireForm::Gpu, VpUnit::CodingEvidence::kUnitPath);
			if (SceneSeamUsers().fetch_sub(1, std::memory_order_acq_rel) == 1)
			{
				MotionValidity::State::ConfirmedCutFn ours = &ConfirmedCutAt;
				MotionValidity::State::ConfirmedCutReader().compare_exchange_strong(ours, nullptr, std::memory_order_acq_rel);
				MotionValidity::State::ConfirmedCutForHostFn oursHost = &ConfirmedCutAtHost;
				MotionValidity::State::ConfirmedCutHostReader().compare_exchange_strong(oursHost, nullptr, std::memory_order_acq_rel);
			}
			std::vector<std::shared_ptr<HostRecord>> all;
			records_.ForEach([&all](const void*, const std::shared_ptr<HostRecord>& rec) { all.push_back(rec); });
			for (const std::shared_ptr<HostRecord>& rec : all)
			{
				rec->plGpu.store(nullptr, std::memory_order_release);
				std::atomic_store(&rec->sealObserver, std::shared_ptr<const IExternalDemand::SealObserver>());
				std::atomic_store(&rec->externalLiveFill, std::shared_ptr<const IExternalDemand::ExternalLiveFill>());
				if (const std::shared_ptr<HostState> st = std::atomic_load(&rec->lane))
					Teardown(st, false, false);   // process end: the render device may already be gone
				VpFrameAnalysis::SourceFrameTap::SetStoreDemand(rec->host, false, std::string());
				Resync::ResyncExtension::SetSealDemand(rec->host, false);
				VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(rec->host);
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo))
					DetachMemoGpu(*mh, false);   // process end: abandon, never touch a dead pl_gpu
			}
		}

		// =========================================================================

			const VpSkeleton::Registry& NameRegistry()
			{
				static const VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts(false, false, 0.0, 0);
				return reg;
			}

		Vpv::Capture::SourceRing::Stats TapRingStats(const void* host)
		{
			if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host))
				return capture->sourceRing.GetStats();
			if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host))
			{
				if (const auto* ring = dynamic_cast<const Vpv::Capture::SourceRing*>(feed.get()))
					return ring->GetStats();
			}
			return Vpv::Capture::SourceRing::Stats();
		}

		bool ReadEngineGlobal(VpMotion::IVectorEngine& e, uint64_t seq, VpMotion::GlobalVec& g)
		{
			return e.GlobalFromEngine() && e.EngineGlobal(seq, g) && g.valid;
		}

		void AddReportConsumes(ConsumerDecl& report, bool laneRaiseEmpty)
		{
			const VpSkeleton::ProductId consumed[] = { VpSkeleton::kP1HalfLuma, VpSkeleton::kP4SourceStats, VpSkeleton::kP10GrainSplit,
				VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
			const size_t reported = laneRaiseEmpty ? sizeof(consumed) / sizeof(consumed[0]) : 2u;
			for (size_t i = 0; i < reported; ++i)
				VpSkeleton::AddConsume(report, consumed[i],
					consumed[i] == VpSkeleton::kP4SourceStats ? uint8_t(kScenePrimeFrames) : uint8_t(0));
		}

		std::string FormatGpuShedSummary(const Bundle& b, const VpSkeleton::LaneState& ls)
		{
			std::string shed;
			const VpSkeleton::ProductId gpuIds[] = { VpSkeleton::kP10GrainSplit, VpSkeleton::kP11RegionBlockStats,
				VpSkeleton::kP12LightLevel };
			for (VpSkeleton::ProductId id : gpuIds)
			{
				const VpSkeleton::TierEntry* e = ls.plan.Find(id);
				if (e != nullptr && e->why == VpSkeleton::GrantWhy::OverBudget && b.registry.Has(id))
					shed += std::string(shed.empty() ? "" : ", ") + b.registry.Get(id).name + " (T" +
						std::to_string(static_cast<unsigned>(e->tier)) + ")";
			}
			return shed;
		}

		VpSkeleton::ProductId RegionProductId()
		{
			for (uint8_t pid = 0; pid < VpSkeleton::kSkeletonProductEnd; ++pid)
			{
				if (static_cast<VpSkeleton::ProductId>(pid) == VpSkeleton::kP11RegionBlockStats)
					return static_cast<VpSkeleton::ProductId>(pid);
			}
			return VpSkeleton::kSkeletonProductEnd;
		}

		void AppendGpuProductCostLines(const SkeletonGpuDispatcher& gd, std::vector<std::string>& full)
		{
			const VpSkeleton::ProductId costIds[] = { VpSkeleton::kP10GrainSplit, VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
			const char* costNames[] = { "P10 grain split", "P11 region block stats", "P12 light level" };
			for (size_t i = 0; i < 3; ++i)
			{
				const std::string costLine = FormatCostLine(costNames[i], gd.CostOf(costIds[i]));
				if (!costLine.empty())
					full.push_back(costLine);
			}
		}

		// 9. U7 Scene Classification, Fade-Run Tracking & Scene Product
		// =========================================================================

		// The scene of `seq`: the sequence law's verdict (U7 v2, the renderer's CutTracker over the P4 records) and the fade over `seq - 1` ->
		// `seq` (U7 v3: the pair law's OR the multi-frame law's, SceneRunBefore / FoldFadeRun). This is the classification only; the SCENE
		// PRODUCT (SceneOf / FillScene below) stores its delivered cut / fade in the frame-analysis store's scene group once per frame and
		// serves readers from there.
		namespace
		{
			// The U7 fade run that ends at P4(seq - 1) = `prev` (get-or-compute, rule 2): the ring's entry when it ends at that very record
			// (the seal classifies every frame in order, so this is the normal case); else rebuilt forward from the older P4 records the lane
			// still holds (at most kSceneRunRing - 1 pairs back, inside the P4 read lag kScenePrimeFrames, starting from a ring entry that
			// ends at the oldest of them, or from an empty run); nothing older readable: an empty run, i.e. the pair law alone for this pair.
			// Thread ownership: called exclusively by SceneFactsFor under st.sceneRunMutex — primarily synchronously on the Renderer render
			// thread via SkeletonModule::Begin -> FillScene -> SceneFactsFor (at each frame's seal, before st.renderBeginUs starts), plus
			// render-thread SceneOf consumers (DetailPulse / TextureRestore, AdaptiveDownscale, LedMeasurement) and possible off-render-thread
			// SceneOf / SceneFactsOf queries (e.g. LED look-ahead walk).
			// The rebuild is NOT always equivalent to the ring path: unless it joins a ring entry or reaches the first frame (P4(1)), its run
			// starts at most kSceneRunRing - 1 pairs back, so less gain has built up and a slow fade can be found later. That reduced-evidence
			// path is counted (sceneRunReduced, SceneCounters::fadeRunReduced, the "Skeleton scene" status line, rule 5); an exact rebuild
			// is counted as sceneRunRebuilt. Rebuild latency is measured only on the ring-miss rebuild path (zero clock overhead on ring hits).
			VpUnit::CutFadeJudge::FadeRun SceneRunBefore(HostState& st, Bundle& b, uint64_t seq, const VpLaneProducts::SourceStatsRecord& prev, bool ahead)
			{
				using VpUnit::CutFadeJudge::FadeRun;
				const auto entryEndingAt = [&st](uint64_t s, const VpLaneProducts::SourceStatsRecord& r, FadeRun& out) {
					// The render ring first, then the ahead ring (S2b C1): whichever holds the run that ends at this very record.
					const HostState::SceneRunEntry* const rings[2] = { st.sceneRuns, st.sceneRunsAhead };
					for (const HostState::SceneRunEntry* ring : rings)
					{
						const HostState::SceneRunEntry& en = ring[static_cast<size_t>(s % kSceneRunRing)];
						if (en.seq == s && VpUnit::CutFadeJudge::FadeRunEndsAt(en.run, r))
						{
							out = en.run;
							return true;
						}
					}
					return false;
				};
				FadeRun run;
				if (entryEndingAt(seq - 1, prev, run))
					return run;
				if (seq <= 2)
					return run;
				const auto rebuildT0 = std::chrono::steady_clock::now();
				// recs[i] = P4(seq - 1 - i); the oldest one is P4(oldest).
				std::vector<VpLaneProducts::SourceStatsRecord> recs(1, prev);
				uint64_t oldest = seq - 1;
				FadeRun start;
				bool joined = false;
				while (recs.size() < kScenePrimeFrames && oldest > 1)
				{
					VpLaneProducts::SourceStatsRecord older;
					if (!ReadP4(b, oldest - 1, &older))
						break;
					recs.push_back(older);
					--oldest;
					if (entryEndingAt(oldest, recs.back(), start))
					{
						joined = true;
						break;
					}
				}
				run = start;
				VpUnit::CutFadeJudge::AlignedPairCache cache;
				for (size_t i = recs.size() - 1; i > 0; --i)
				{
					const uint64_t pairSeq = seq - static_cast<uint64_t>(i);
					const uint64_t prevPrint = PairRecordPrint(recs[i]);
					const uint64_t curPrint = PairRecordPrint(recs[i - 1]);
					const HostState::SceneRunEntry* pairHit = nullptr;
					const HostState::SceneRunEntry* const rings[2] = { st.sceneRuns, st.sceneRunsAhead };
					for (const HostState::SceneRunEntry* ring : rings)
					{
						const HostState::SceneRunEntry& en = ring[static_cast<size_t>(pairSeq % kSceneRunRing)];
						if (en.seq == pairSeq && en.hasPair && en.prevPrint == prevPrint && en.curPrint == curPrint)
						{
							pairHit = &en;
							break;
						}
					}
					VpLaneProducts::EventSignals rawE;
					VpUnit::CutFadeJudge::AlignedPairCache* foldCache = nullptr;
					if (pairHit != nullptr)
					{
						rawE = pairHit->rawPairEvents;
						cache.valid = false;
						cache.adjFitValid = false;
					}
					else
					{
						// Attribute each rebuilt pair's U7 call to its own sequence (pairSeq) and retain the folded entry in the
						// ring so a subsequent SceneFactsFor(pairSeq) reuses it instead of recomputing ClassifyEvents.
						const ::ComputeOnce::FrameScope pairScope(static_cast<int64_t>(pairSeq), "scene", 2);
						rawE = VpUnit::CutFadeJudge::ClassifyEvents(recs[i], recs[i - 1], false, false, &cache);
						foldCache = &cache;
					}
					VpLaneProducts::EventSignals e = rawE;
					double stepKeep = 1.0;
					const bool stepFade = VpUnit::CutFadeJudge::FoldFadeRun(recs[i], recs[i - 1], e, run, &stepKeep, foldCache);
					const double pairFadeKeep = VpUnit::CutFadeJudge::FrameFadeKeep(recs[i], recs[i - 1], e.fade, stepFade, stepKeep);
					e.fade = stepFade || e.fade;
					HostState::SceneRunEntry& stepEntry = (ahead ? st.sceneRunsAhead : st.sceneRuns)[static_cast<size_t>(pairSeq % kSceneRunRing)];
					if (stepEntry.seq <= pairSeq)
					{
						stepEntry.seq = pairSeq;
						stepEntry.hasPair = true;
						stepEntry.prevPrint = prevPrint;
						stepEntry.curPrint = curPrint;
						stepEntry.events = e;
						stepEntry.rawPairEvents = rawE;
						stepEntry.fadeKeep = pairFadeKeep;
						stepEntry.run = run;
					}
				}
				const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - rebuildT0).count();
				const uint64_t us = elapsedUs > 0 ? static_cast<uint64_t>(elapsedUs) : 0u;
				st.sceneRunRebuildUsTotal.fetch_add(us, std::memory_order_relaxed);
				st.sceneRunRebuildUsLast.store(us, std::memory_order_relaxed);
				uint64_t prevMax = st.sceneRunRebuildUsMax.load(std::memory_order_relaxed);
				while (us > prevMax && !st.sceneRunRebuildUsMax.compare_exchange_weak(
					prevMax, us, std::memory_order_relaxed, std::memory_order_relaxed))
				{
				}
				// Publish rebuild count with release ordering AFTER timing updates so concurrent readers acquiring
				// sceneRunRebuilt / sceneRunReduced never observe a nonzero rebuild count with 0.00 ms timing.
				// Exact when the walk joined a ring entry or reached the stream's first frame (nothing earlier to know); else reduced evidence.
				if (joined || oldest <= 1)
					st.sceneRunRebuilt.fetch_add(1, std::memory_order_release);
				else
					st.sceneRunReduced.fetch_add(1, std::memory_order_release);
				return run;
			}
		}

			// HIGH-3c: Thread-safe, non-mutating check whether `targetSeq` has either a published/cached P4 record
			// or an available P1/source frame from which P4 can be computed, so SceneFactsFor never invokes
			// memo->Acquire(kP4SourceStats, droppedSeq, Cpu) across a backlog-flush gap and poisons kP1HalfLuma / kP4SourceStats
			// with OwnerDeclined.
			bool HasP4OrSource(const Bundle& bundle, uint64_t targetSeq)
			{
				if (targetSeq == 0)
					return false;
				if (bundle.memo && bundle.memo->IsDropped(targetSeq))
					return false;
				if (bundle.memo && bundle.memo->HasReadyCpu(VpSkeleton::kP4SourceStats, targetSeq))
					return true;
				const std::shared_ptr<VpSkeleton::LaneState> ls = bundle.lane.State();
				bool p4Released = false;
				if (ls)
				{
					const VpIndicator::Indicator* ind = ls->indicator;
					if (ls->table)
					{
						if (const VpSkeleton::SlotSet* s4 = ls->table->Find(VpSkeleton::kP4SourceStats))
						{
							const VpSkeleton::Node* n4 = ls->table->NodeOf(VpSkeleton::kP4SourceStats);
							if (VpSkeleton::PublishedSlotValid(*s4, targetSeq, ind, n4 ? n4->reads : ~VpIndicator::CounterMask(0)))
								return true;
							if (targetSeq >= ls->firstSeq && targetSeq <= VpSkeleton::kSlotSeqMask - s4->Ring())
							{
								const VpSkeleton::SlotState s4s = s4->StateOf(targetSeq);
								p4Released = (s4s == VpSkeleton::SlotState::Released || s4s == VpSkeleton::SlotState::ReleasedLaneOwned);
							}
						}
						if (!p4Released)
						{
							if (const VpSkeleton::SlotSet* s1 = ls->table->Find(VpSkeleton::kP1HalfLuma))
							{
								const VpSkeleton::Node* n1 = ls->table->NodeOf(VpSkeleton::kP1HalfLuma);
								if (VpSkeleton::PublishedSlotValid(*s1, targetSeq, ind, n1 ? n1->reads : ~VpIndicator::CounterMask(0)))
									return true;
							}
						}
					}
					if (!p4Released && ls->ring && ls->ring->Find(targetSeq, nullptr))
						return true;
				}
				if (!p4Released && bundle.memo && bundle.memo->HasReadyCpu(VpSkeleton::kP1HalfLuma, targetSeq))
					return true;
				if (ls && ls->table)
				{
					const VpIndicator::Indicator* ind = ls->indicator;
					const bool handedOver = (ind != nullptr && ind->HandedOver());
					if (!handedOver)
					{
						if (const std::shared_ptr<const VpSkeleton::CarriedCpuCache> carried = bundle.lane.CarriedCpu())
						{
							const int p4Idx = ls->IndexOf(VpSkeleton::kP4SourceStats);
							const size_t p4Bytes = (p4Idx >= 0 && static_cast<size_t>(p4Idx) < ls->bufs.size() && ls->bufs[static_cast<size_t>(p4Idx)])
								? ls->bufs[static_cast<size_t>(p4Idx)]->Bytes() : size_t(0);
							const VpSkeleton::SlotSet* s4 = ls->table->Find(VpSkeleton::kP4SourceStats);
							if (p4Bytes > 0 && s4 != nullptr && !VpSkeleton::SlotBlocksCarried(*s4, targetSeq)
								&& carried->Find(VpSkeleton::kP4SourceStats, targetSeq, p4Bytes, ind))
								return true;
							if (!p4Released)
							{
								const int p1Idx = ls->IndexOf(VpSkeleton::kP1HalfLuma);
								const size_t p1Bytes = (p1Idx >= 0 && static_cast<size_t>(p1Idx) < ls->bufs.size() && ls->bufs[static_cast<size_t>(p1Idx)])
									? ls->bufs[static_cast<size_t>(p1Idx)]->Bytes() : size_t(0);
								const VpSkeleton::SlotSet* s1 = ls->table->Find(VpSkeleton::kP1HalfLuma);
								if (p1Bytes > 0 && s1 != nullptr && !VpSkeleton::SlotBlocksCarried(*s1, targetSeq)
									&& carried->Find(VpSkeleton::kP1HalfLuma, targetSeq, p1Bytes, ind))
									return true;
							}
						}
					}
				}
				return false;
			}

		namespace
		{
			// SceneFactsOf's body; `done` (may be nullptr) gets the frames whose confirmed sequence verdict arrived in this call.
			// `ahead` (GF-P2a S2b): `seq` is ahead of the render seal (SkeletonMemo::AheadOfSeal). Its fade run is folded as usual and kept in
			// the AHEAD ring (sceneRunsAhead, C1), never in sceneRuns: an ahead frame 8+ out would overwrite the render frames' entries, and
			// their runs would then be rebuilt with reduced evidence (sceneRunReduced). With the store on the walk front is usually the only
			// fill of a frame (the seal finds its confirmed group), so the ahead ring is what keeps that chain exact.
			bool SceneFactsFor(HostState& st, Bundle& bundle, uint64_t seq, SceneFacts& out, std::vector<uint64_t>* done, bool ahead)
			{
				out = SceneFacts();
				if (seq < 2)
				{
					out.why = "no previous frame";
					return false;
				}
				// GET-OR-COMPUTE-AND-PUBLISH (OD 11-12 17:26 / 11-13 13:34): P4 of both frames is ASKED for through the renderer's memo, not peeked.
				// A sealed / live slot is served through the lane binder exactly as ReadOf did; a frame AHEAD of the seal makes P4 in the lane's own
				// slot now (or reuses the published one, never twice); off the render thread the lane's published bytes are copied. Both results
				// stay alive (their pins) until both records are decoded.
				// C5-SKREDS: the sequence judge below reads P4 of every frame from its tracker's newest up to `seq` (ReadP4, a peek); a frame
				// between the seal and seq - 1 that nobody asked for yet would be unreadable and END the judge's part there (its rule), so an
				// ahead frame would be judged without its context (a real cut two frames ahead of the seal judged no cut). On the render
				// thread those frames are got-or-computed too, in order, through the same memo (made once: the seal later accepts them).
				if (ahead && seq >= 3 && bundle.memo->OnRenderThread())
				{
					uint64_t first = seq - 1;
					while (first > 1 && seq - first < kScenePrimeFrames && bundle.memo->AheadOfSeal(first - 1))
						--first;
					for (uint64_t s = first; s + 1 < seq; ++s)
						if (HasP4OrSource(bundle, s))
							(void)bundle.memo->Acquire(VpSkeleton::kP4SourceStats, s, VpSkeleton::AcquireForm::Cpu);   // the record stays in its slot / spot
				}
				// HIGH-3c: verify both `seq` and `seq - 1` have source/P1/P4 before Acquire so a dropped frame across a
				// backlog-flush gap returns cleanly (counted as sceneNotReady by Begin) instead of latching OwnerDeclined.
				if (!HasP4OrSource(bundle, seq))
				{
					VpSkeleton::AcquireCause admitCause = VpSkeleton::AcquireCause::None;
					out.why = !bundle.memo->CheckAheadAdmitted(VpSkeleton::kP4SourceStats, seq, admitCause)
						? VpSkeleton::Token(admitCause)
						: "source frame dropped or unavailable";
					return false;
				}
				if (!HasP4OrSource(bundle, seq - 1))
				{
					VpSkeleton::AcquireCause admitCause = VpSkeleton::AcquireCause::None;
					out.why = !bundle.memo->CheckAheadAdmitted(VpSkeleton::kP4SourceStats, seq - 1, admitCause)
						? VpSkeleton::Token(admitCause)
						: "previous frame dropped or unavailable";
					return false;
				}
				const VpSkeleton::AcquireResult cur = bundle.memo->Acquire(VpSkeleton::kP4SourceStats, seq, VpSkeleton::AcquireForm::Cpu);
				const VpSkeleton::AcquireResult prev = bundle.memo->Acquire(VpSkeleton::kP4SourceStats, seq - 1, VpSkeleton::AcquireForm::Cpu);
				VpLaneProducts::SourceStatsRecord a, c;
				if (!cur.Ok() || !prev.Ok() || cur.cpu == nullptr || prev.cpu == nullptr || cur.cpuBytes != VpLaneProducts::kStatsBytes ||
					prev.cpuBytes != VpLaneProducts::kStatsBytes || !VpLaneProducts::ReadSourceStats(prev.cpu, prev.cpuBytes, &a) ||
					!VpLaneProducts::ReadSourceStats(cur.cpu, cur.cpuBytes, &c))
				{
					const VpSkeleton::AcquireResult& bad = !cur.Ok() ? cur : prev;
					out.why = !bad.Ok() ? VpSkeleton::Token(bad.cause) : "P4 record unreadable";
					return false;
				}
				// Scene EVENTS (cut / fade / flash) are scene facts: classified from the P4 records alone. This function reads NO validity source
				// (no VpIndicator::TemporalValid, no Indicator at all): whether a vector pair is usable across a resync is answered only by the P5a
				// MotionValidity facade (coordinator ruling 2026-11-08; tools/test_check_shared_units.py test_scene_facts_reads_no_validity_source).
				// Intentionally retains the literal 4-argument VpLaneProducts::ClassifyEvents(a, c, false, false) call pinned by
				// test_scene_facts_reads_no_validity_source; SceneRunBefore's 7-pair rebuild loop wires AlignedPairCache directly through
				// VpUnit::CutFadeJudge::ClassifyEvents, and FoldFadeRun eliminates its internal redundant AlignGrid calls via FitGridFadeAligned.
				VpLaneProducts::EventSignals e;
				VpLaneProducts::EventSignals rawPairEvents;
				double fadeKeep = 1.0;
				{
					// U7 v3: the multi-frame fade law folds this pair into the run that ends at P4(seq - 1); the run that ends here is kept for
					// seq + 1. The run is ended by the pair law's cut / flash (the law as designed: one record pair at a time, independent of
					// the sequence verdict's one-frame delivery); a sequence-law cut still restarts every consumer whatever the fade says.
					// The frame's history keep (the partial reset, owner 2026-11-15) comes from the same fold: CutFadeJudge::FrameFadeKeep.
					std::lock_guard<std::mutex> runLock(st.sceneRunMutex);
					const uint64_t prevPrint = PairRecordPrint(a);
					const uint64_t curPrint = PairRecordPrint(c);
					const HostState::SceneRunEntry* hit = nullptr;
					const HostState::SceneRunEntry* pairHit = nullptr;
					const HostState::SceneRunEntry* const rings[2] = { st.sceneRuns, st.sceneRunsAhead };
					for (const HostState::SceneRunEntry* ring : rings)
					{
						const HostState::SceneRunEntry& en = ring[static_cast<size_t>(seq % kSceneRunRing)];
						if (en.seq == seq && en.hasPair && en.prevPrint == prevPrint && en.curPrint == curPrint)
						{
							if (pairHit == nullptr)
								pairHit = &en;
							if (VpUnit::CutFadeJudge::FadeRunEndsAt(en.run, c))
							{
								hit = &en;
								break;
							}
						}
					}
					if (hit != nullptr)
					{
						e = hit->events;
						rawPairEvents = hit->rawPairEvents;
						fadeKeep = hit->fadeKeep;
						HostState::SceneRunEntry& dst = st.sceneRuns[static_cast<size_t>(seq % kSceneRunRing)];
						if (!ahead && hit != &dst && dst.seq <= seq)
							dst = *hit;
					}
					else
					{
						if (pairHit != nullptr)
						{
							rawPairEvents = pairHit->rawPairEvents;
							e = rawPairEvents;
						}
						else
						{
							// Attribute U7 ClassifyEvents to `seq` even when SceneOf/SceneFactsOf is called ahead of seal
							// (e.g. SourceAheadWalk after AfterPresent of an earlier frame) or off the render thread.
							const ::ComputeOnce::ThreadFrame tf = ::ComputeOnce::Current();
							const bool sameFrame = tf.seq == static_cast<int64_t>(seq) && tf.context != nullptr;
							const ::ComputeOnce::FrameScope u7Scope(static_cast<int64_t>(seq),
								sameFrame ? tf.context : "scene", sameFrame ? tf.contextId : (ahead ? 1 : 0));
							e = VpLaneProducts::ClassifyEvents(a, c, false, false);
							rawPairEvents = e;
						}
						VpUnit::CutFadeJudge::FadeRun run = SceneRunBefore(st, bundle, seq, a, ahead);
						double runKeep = 1.0;
						const bool runFade = VpUnit::CutFadeJudge::FoldFadeRun(a, c, e, run, &runKeep);
						fadeKeep = VpUnit::CutFadeJudge::FrameFadeKeep(a, c, e.fade, runFade, runKeep);
						e.fade = runFade || e.fade;
						// S2b C1: an ahead frame keeps its run in the ahead ring (the walk front chains exactly; render entries are never clobbered).
						HostState::SceneRunEntry& kept = (ahead ? st.sceneRunsAhead : st.sceneRuns)[static_cast<size_t>(seq % kSceneRunRing)];
						if (kept.seq <= seq)
						{
							kept.seq = seq;
							kept.hasPair = true;
							kept.prevPrint = prevPrint;
							kept.curPrint = curPrint;
							kept.events = e;
							kept.rawPairEvents = rawPairEvents;
							kept.fadeKeep = fadeKeep;
							kept.run = run;
						}
					}
				}
				// U7 v2: cut / flash / cutPossible / strength from the sequence law (the renderer's tracker).
				VpUnit::CutFadeJudge::CutVerdict v;
				{
					std::lock_guard<std::mutex> lock(st.sceneMutex);
					v = SceneVerdictLocked(st, bundle, seq, done, &rawPairEvents, ahead);
				}
				if (!v.known)
				{
					out.why = "P4 record unreadable";   // the sequence judge could not read the frame's record (15c-code: why names every miss)
					return false;
				}
				out.valid = true;
				out.cut = v.cut;
				out.cutPossible = v.candidate;
				out.flash = v.flash;
				out.fadeBoundaryCompleted = v.fadeBoundaryCompleted;
				out.confirmed = v.confirmed;
				out.gridLaw = v.gridLaw;
				out.cutStrength = v.strength;
				out.pairCut = e.cut;
				out.pairCutPossible = e.cutPossible;
				out.pairFlash = e.flash;
				out.fade = e.fade;
				out.fadeKeep = static_cast<float>(fadeKeep);
				out.histDistance = e.histDistance;
				out.prevMean = a.mean;
				out.curMean = c.mean;
				out.prevSpread = a.p99 > a.p01 ? a.p99 - a.p01 : 0u;
				out.curSpread = c.p99 > c.p01 ? c.p99 - c.p01 : 0u;
				out.rectFound = c.rectFound != 0;
				out.rectX0 = c.rectX0;
				out.rectY0 = c.rectY0;
				out.rectX1 = c.rectX1;
				out.rectY1 = c.rectY1;
				return true;
			}

			// The same, ahead-ness read from the renderer's memo now (SceneFactsOf).
			bool SceneFactsFor(HostState& st, Bundle& bundle, uint64_t seq, SceneFacts& out, std::vector<uint64_t>* done)
			{
				return SceneFactsFor(st, bundle, seq, out, done, bundle.memo->AheadOfSeal(seq));
			}
		}

		bool SkeletonModule::SceneFactsOf(const void* host, uint64_t seq, SceneFacts& out) const
		{
			out = SceneFacts();
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
			{
				out.why = "unknown renderer";
				return false;
			}
			const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle);
			if (!b || !b->memo)
			{
				out.why = "no analysis lane";
				return false;
			}
			return SceneFactsFor(*st, *b, seq, out, nullptr);   // 15c-code's memo Acquire of the P4 pair lives in SceneFactsFor (U7 v2 body)
		}

		// The scene product's one fill: judge the frame (SceneFactsFor), decide the delivered cut, write the store's scene group when the store
		// holds the frame's record and confirm the provisional groups of earlier frames. The same body serves the seal (Begin) and a reader that
		// arrives before the seal / with no record.
		bool SkeletonModule::FillScene(HostState& st, uint64_t seq, SceneAnswer* answer) const
		{
			FrameAnalysis::Scene scene;
			scene.origin = FrameAnalysis::SceneOrigin::Vp;
			bool cached = false;
			{
				std::lock_guard<std::mutex> lock(st.sceneMutex);
				if (st.sceneCacheValid && st.sceneCacheSeq == seq)
				{
					scene.cut = st.sceneCacheCut;
					scene.fade = st.sceneCacheFade;
					scene.cutLate = st.sceneCacheLate;
					scene.cutHere = st.sceneCacheHere;
					scene.flash = st.sceneCacheFlash;
					scene.cutPossible = st.sceneCacheCutPossible;
					scene.confirmed = st.sceneCacheConfirmed;
					scene.cutStrength = st.sceneCacheStrength;
					scene.fadeKeep = st.sceneCacheFadeKeep;
					scene.fadeBoundaryCompleted = st.sceneCacheFadeBoundaryCompleted;
					cached = true;
				}
			}
			// U7 v2: frames whose confirmed verdict arrived with this frame (normally seq - 1); their Vp groups are rewritten below.
			std::vector<uint64_t> done;
			bool ahead = false;   // MUST-7: this frame is ahead of the render seal (set below for a classified frame)
			// MUST-8: one hold of st.sceneMutex from the delivery decision through the store publish and the confirmation rewrite, so a
			// provisional publish of seq can never land after (or between) the rewrite of seq by a fill of seq + 1 on another thread.
			// Order: sceneMutex, then the store's own mutex (the store calls nothing back). SceneFactsFor runs before it (it locks itself).
			std::unique_lock<std::mutex> sceneLock(st.sceneMutex, std::defer_lock);
			if (!cached)
			{
				const std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
				// MUST-7 (A20-C5 ruling (A), replacing GV's amendment): the fill is split by RENDER ORDER, not by thread. A frame ahead of
				// the render seal (the LED look-ahead walk) is classified and its own group published (computed once, found by the seal:
				// OD 2026-11-15), but it never claims an earlier frame's late cut except its natural predecessor's, never moves the late
				// search (sceneLastFilled) and never writes the render frame's sceneCache or the render sceneRuns ring (S2b: it keeps its run in sceneRunsAhead).
				ahead = b && b->memo && b->memo->AheadOfSeal(seq);
				// seq - 1 has had its render-order fill (it is not ahead of the seal itself).
				const bool prevRendered = ahead && seq > 1 && !b->memo->AheadOfSeal(seq - 1);
				SceneFacts f;
				if (!b || !b->memo)
					f.why = "no analysis lane";
				if (!b || !b->memo || !SceneFactsFor(st, *b, seq, f, &done, ahead) || !f.valid)
				{
					if (answer)
						answer->why = f.why;
					return false;
				}
				FrameAnalysis::Store* const deliveryStore = VpFrameAnalysis::SourceFrameTap::StoreFor(st.host);
				sceneLock.lock();   // MUST-8: held through the store publish and the confirmation rewrite below
				// Delivery (FrameAnalysis::Scene::cut): this frame's confirmed cut now, else the OLDEST confirmed cut since the last frame
				// judged that did not go out with its own group (it was provisional then): exactly once per cut. Normally that is frame
				// seq - 1 (one frame late); when frame c + 1 had no group (dropped, unsealed or no record) cut c is confirmed at the part end
				// and goes out with the next frame that has one (counted: sceneLateGap). Reach: a gap longer than the tracker's re-prime
				// span (kScenePrimeFrames) restarts the tracker, and a cut inside it is not judged at all (counted as a re-prime, refs/102b).
				// A provisional verdict never delivers a cut (on the
				// footage it holds false cuts the successor removes: refs/102b U7-accuracy).
				HostState::SceneVerdictSlot& own = st.sceneVerdicts[seq % HostState::kSceneVerdicts];
				const bool ownSlot = own.used && own.seq == seq;
				// MUST-8: SceneFactsFor judged outside this lock; a fill of seq + 1 on another thread may have confirmed this frame's
				// verdict since. Its confirmed verdict wins (never a downgrade: only a confirmed slot refreshes a provisional answer).
				if (ownSlot && own.v.known && own.v.confirmed && !f.confirmed)
				{
					f.confirmed = true;
					f.cut = own.v.cut;
					f.flash = own.v.flash;
					f.fadeBoundaryCompleted = own.v.fadeBoundaryCompleted;
					f.cutPossible = own.v.candidate;
					f.cutStrength = own.v.strength;
				}
				bool late = false;
				uint64_t nextUndelivered = 0;
				if (ownSlot && own.carriesLate)
					late = true;   // a re-fill of the same picture: the late cut it carried stays with it
				else if (ahead)
				{
					// MUST-7: an ahead fill claims only frame seq - 1's late cut (its natural successor's delivery), and only when that
					// frame's own group can no longer carry it: seq - 1 had its render-order fill already, or its Vp group is out (the `done`
					// rewrite below confirms it, so the seal skips it and the cut would otherwise be stranded). Anything older belongs to the
					// render-order fills (frame N + 1 delivers cut N, never an ahead N + k).
					const uint64_t d = seq - 1;
					HostState::SceneVerdictSlot& c = st.sceneVerdicts[d % HostState::kSceneVerdicts];
					if (d >= 1 && c.used && c.seq == d && c.v.known && c.v.confirmed && c.v.cut && !c.deliveredOwn && !c.deliveredLate)
					{
						bool claim = prevRendered;
						if (!claim && deliveryStore != nullptr && deliveryStore->Enabled())
						{
							// Its group is out (the seal will skip it once confirmed), or it has no record at all (records open at
							// arrival, so seq - 1 was dropped or evicted: it never gets a group of its own).
							FrameAnalysis::Scene g;
							claim = (deliveryStore->PeekScene(d, g) && g.origin == FrameAnalysis::SceneOrigin::Vp) || !deliveryStore->HasRecord(d);
						}
						else if (!claim)
						{
							// C5-SKREDS (owner: the store on / off judge alike, no silent difference): with the store off seq - 1 has no group
							// that could ever carry its cut, and its natural successor (this frame) is the one that delivers it in render order
							// anyway (the late search below). The ahead fill delivers it now, kept in this frame's slot (gate N1 below:
							// carriesLate, so the render-order re-fill of this frame carries the same cut, exactly once).
							claim = true;
						}
						// Gate N1: the claim must be kept somewhere: this frame's slot (carriesLate, so a re-fill carries it) or its store
						// record (the published group). Without either (JudgeSceneApart far past the tracker, no record yet) the render-order
						// fill delivers it instead.
						if (claim && !ownSlot)
							claim = deliveryStore != nullptr && deliveryStore->Enabled() && deliveryStore->HasRecord(seq);
						if (claim)
						{
							late = true;
							c.deliveredLate = true;
							if (ownSlot)
								own.carriesLate = true;
							st.sceneLate.fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
				else
				{
					uint64_t lowest = seq - 1;
					if (st.sceneHasFilled && st.sceneLastFilled < seq)
						lowest = st.sceneLastFilled;
					if (seq - lowest > HostState::kSceneVerdicts - 1)
						lowest = seq - (HostState::kSceneVerdicts - 1);
					if (lowest == 0)
						lowest = 1;
					for (uint64_t d = lowest; d < seq; ++d)
					{
						HostState::SceneVerdictSlot& c = st.sceneVerdicts[d % HostState::kSceneVerdicts];
						if (c.used && c.seq == d && c.v.known && c.v.confirmed && c.v.cut && !c.deliveredOwn && !c.deliveredLate)
						{
							if (late)
							{
								// A second undelivered cut in the window (one cut per group): the next fill starts its search here.
								nextUndelivered = d;
								break;
							}
							late = true;
							c.deliveredLate = true;
							if (ownSlot)
								own.carriesLate = true;
							st.sceneLate.fetch_add(1, std::memory_order_relaxed);
							if (d + 1 < seq)
								st.sceneLateGap.fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
				if (ahead)
				{
					// MUST-7: the late search is the render order's (an ahead frame neither starts nor moves it).
				}
				else if (nextUndelivered != 0)
				{
					st.sceneHasFilled = true;
					st.sceneLastFilled = nextUndelivered;   // still owed: the next fill delivers it
				}
				else if (!st.sceneHasFilled || seq > st.sceneLastFilled || seq + HostState::kSceneVerdicts < st.sceneLastFilled)
				{
					st.sceneHasFilled = true;
					st.sceneLastFilled = seq;   // a seek back (far below the newest) starts the search over
				}
				bool fadeLate = false;
				if (ownSlot && own.carriesFadeLate)
				{
					fadeLate = true;
				}
				else if (ahead)
				{
					const uint64_t d = seq - 1;
					HostState::SceneVerdictSlot& c = st.sceneVerdicts[d % HostState::kSceneVerdicts];
					if (d >= 1 && c.used && c.seq == d && c.v.known && c.v.confirmed && c.v.fadeBoundaryCompleted &&
						!c.deliveredFadeOwn && !c.deliveredFadeLate)
					{
						bool claim = prevRendered;
						if (!claim && deliveryStore != nullptr && deliveryStore->Enabled())
						{
							FrameAnalysis::Scene g;
							claim = (deliveryStore->PeekScene(d, g) && g.origin == FrameAnalysis::SceneOrigin::Vp) || !deliveryStore->HasRecord(d);
						}
						else if (!claim)
						{
							claim = true;
						}
						if (claim && !ownSlot)
							claim = deliveryStore != nullptr && deliveryStore->Enabled() && deliveryStore->HasRecord(seq);
						if (claim)
						{
							fadeLate = true;
							c.deliveredFadeLate = true;
							if (ownSlot)
								own.carriesFadeLate = true;
						}
					}
				}
				else if (seq > 1)
				{
					uint64_t fadeLowest = seq > HostState::kSceneVerdicts ? seq - (HostState::kSceneVerdicts - 1) : 1;
					for (uint64_t d = fadeLowest; d < seq; ++d)
					{
						HostState::SceneVerdictSlot& c = st.sceneVerdicts[d % HostState::kSceneVerdicts];
						if (c.used && c.seq == d && c.v.known && c.v.confirmed && c.v.fadeBoundaryCompleted &&
							!c.deliveredFadeOwn && !c.deliveredFadeLate)
						{
							fadeLate = true;
							c.deliveredFadeLate = true;
							if (ownSlot)
								own.carriesFadeLate = true;
							break;
						}
					}
				}
				// Already delivered late with a later frame (that frame was filled first): not delivered again here.
				const bool now = f.confirmed && f.cut && !(ownSlot && own.deliveredLate);
				if (now && ownSlot)
					own.deliveredOwn = true;
				const bool fadeNow = f.confirmed && f.fadeBoundaryCompleted && !(ownSlot && own.deliveredFadeLate);
				if (fadeNow && ownSlot)
					own.deliveredFadeOwn = true;
				scene.cut = now || late;
				scene.cutLate = late;
				scene.cutHere = f.cut;
				scene.fade = f.fade;
				scene.flash = f.flash;
				scene.cutPossible = f.cutPossible;
				scene.confirmed = f.confirmed;
				scene.cutStrength = f.cutStrength;
				scene.fadeKeep = f.fadeKeep;   // U7 v3: 1 on a frame that is no fade
				scene.fadeBoundaryCompleted = fadeNow || fadeLate;
				if (f.fade && f.fadeKeep < 1.0f)
					st.sceneFadePartial.fetch_add(1, std::memory_order_relaxed);
				if (!ahead)   // MUST-7: the cache is the render frame's (one frame's classification); an ahead fill never overwrites it
				{
					st.sceneCacheSeq = seq;
					st.sceneCacheValid = true;
					st.sceneCacheCut = scene.cut;
					st.sceneCacheFade = scene.fade;
					st.sceneCacheLate = scene.cutLate;
					st.sceneCacheHere = scene.cutHere;
					st.sceneCacheFlash = scene.flash;
					st.sceneCacheCutPossible = scene.cutPossible;
					st.sceneCacheConfirmed = scene.confirmed;
					st.sceneCacheStrength = scene.cutStrength;
					st.sceneCacheFadeKeep = scene.fadeKeep;
					st.sceneCacheFadeBoundaryCompleted = scene.fadeBoundaryCompleted;
				}
			}
			if (answer)
			{
				answer->known = true;
				answer->cut = scene.cut;
				answer->fade = scene.fade;
				answer->cutLate = scene.cutLate;
				answer->cutHere = scene.cutHere;
				answer->flash = scene.flash;
				answer->cutPossible = scene.cutPossible;
				answer->confirmed = scene.confirmed;
				answer->cutStrength = scene.cutStrength;
				answer->fadeKeep = scene.fadeKeep;
				answer->fadeBoundaryCompleted = scene.fadeBoundaryCompleted;
			}
			if (cached)
				st.sceneCacheHits.fetch_add(1, std::memory_order_relaxed);
			// A store that is registered but OFF (frame_analysis_store=false: the Host always registers it, disabled) takes nothing.
			// Peek-then-publish is not atomic, but the skeleton is the only scene producer today (a second one could at worst be overwritten
			// with the same classification), so no compare-and-set is spent on it.
			if (FrameAnalysis::Store* store = VpFrameAnalysis::SourceFrameTap::StoreFor(st.host))
				if (store->Enabled())
				{
					if (!sceneLock.owns_lock())
						sceneLock.lock();   // MUST-8 (the cached path): the publish and the rewrite are under st.sceneMutex too
					// SceneCounters::published counts records written at a SEAL (render order); an ahead publish is the reader's
					// get-or-compute write, found by the seal later (alreadyPresent), so it is not counted there (MUST-7).
					if (store->PublishScene(seq, scene) && !ahead)
						st.scenePublished.fetch_add(1, std::memory_order_relaxed);
					if (scene.cut || scene.cutHere || scene.fade)
					{
						char scBuf[8] = {};
						if (GetEnvironmentVariableA("VP_TEST_LOG_SCENE_EVENTS", scBuf, sizeof(scBuf)) > 0 && scBuf[0] == '1')
							DebugLog::Log("VP_TEST_SCENE seq=%llu cut=%d cutHere=%d fade=%d confirmed=%d",
								static_cast<unsigned long long>(seq),
								scene.cut ? 1 : 0, scene.cutHere ? 1 : 0, scene.fade ? 1 : 0, scene.confirmed ? 1 : 0);
					}
					if (scene.confirmed && scene.cutHere)
						NoteConfirmedCut(seq);   // pairs into it the veto passed before this group was confirmed
					// The confirmation of earlier frames (normally seq - 1; `done` has any others): only a PROVISIONAL group this module wrote is rewritten
					// (another producer's group, or one already confirmed, is left alone); its fade is kept.
					if (seq > 1)
						done.push_back(seq - 1);
					for (const uint64_t d : done)
					{
						if (d == seq)
							continue;
						FrameAnalysis::Scene old;
						if (!store->PeekScene(d, old) || old.origin != FrameAnalysis::SceneOrigin::Vp || old.confirmed)
							continue;
						// st.sceneMutex is held (sceneLock, MUST-8).
						HostState::SceneVerdictSlot& slot = st.sceneVerdicts[d % HostState::kSceneVerdicts];
						if (!(slot.used && slot.seq == d && slot.v.known && slot.v.confirmed))
							continue;
						const VpUnit::CutFadeJudge::CutVerdict v = slot.v;
						old.cutHere = v.cut;   // the delivered `cut` / cutLate stay as written (exactly once per cut)
						old.flash = v.flash;
						old.cutPossible = v.candidate;
						old.cutStrength = v.strength;
						if (v.fadeBoundaryCompleted && !slot.deliveredFadeLate)
						{
							old.fadeBoundaryCompleted = true;
							slot.deliveredFadeOwn = true;
						}
						old.confirmed = true;
						if (store->PublishScene(d, old))
							st.sceneRepublished.fetch_add(1, std::memory_order_relaxed);
						if (old.cut || old.cutHere || old.fade)
						{
							char scBuf[8] = {};
							if (GetEnvironmentVariableA("VP_TEST_LOG_SCENE_EVENTS", scBuf, sizeof(scBuf)) > 0 && scBuf[0] == '1')
								DebugLog::Log("VP_TEST_SCENE seq=%llu cut=%d cutHere=%d fade=%d confirmed=%d",
									static_cast<unsigned long long>(d),
									old.cut ? 1 : 0, old.cutHere ? 1 : 0, old.fade ? 1 : 0, old.confirmed ? 1 : 0);
						}
						if (v.cut)
							NoteConfirmedCut(d);
					}
				}
			return true;
		}

		bool SkeletonModule::HasSourceFrame(const void* host, uint64_t seq) const
		{
			if (seq == 0)
				return false;
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || !st->active.load(std::memory_order_acquire))
				return false;
			if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
			{
				if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
				{
					if (ls->ring && ls->ring->Find(seq, nullptr))
						return true;
					if (ls->table)
					{
						const VpIndicator::Indicator* ind = ls->indicator;
						if (const VpSkeleton::SlotSet* s4 = ls->table->Find(VpSkeleton::kP4SourceStats))
						{
							const VpSkeleton::Node* n4 = ls->table->NodeOf(VpSkeleton::kP4SourceStats);
							if (VpSkeleton::PublishedSlotValid(*s4, seq, ind, n4 ? n4->reads : ~VpIndicator::CounterMask(0)))
								return true;
						}
						if (const VpSkeleton::SlotSet* s1 = ls->table->Find(VpSkeleton::kP1HalfLuma))
						{
							const VpSkeleton::Node* n1 = ls->table->NodeOf(VpSkeleton::kP1HalfLuma);
							if (VpSkeleton::PublishedSlotValid(*s1, seq, ind, n1 ? n1->reads : ~VpIndicator::CounterMask(0)))
								return true;
						}
					}
				}
			}
			{
				std::lock_guard<std::mutex> lock(st->pendingMutex);
				for (const VpSkeleton::SourceFrameView& v : st->pending)
					if (v.seq == seq)
						return true;
			}
			return false;
		}

		SceneAnswer SkeletonModule::SceneOf(const void* host, uint64_t seq) const
		{
			SceneAnswer a;
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
			{
				a.why = "unknown renderer";
				return a;
			}
			if (FrameAnalysis::Store* store = VpFrameAnalysis::SourceFrameTap::StoreFor(host))
			{
				FrameAnalysis::Scene scene;
				if (store->PeekScene(seq, scene))
				{
					a.known = true;
					a.cut = scene.cut;
					a.fade = scene.fade;
					a.cutLate = scene.cutLate;
					a.cutHere = scene.cutHere;
					a.flash = scene.flash;
					a.cutPossible = scene.cutPossible;
					a.confirmed = scene.confirmed;
					a.cutStrength = scene.cutStrength;
					a.fadeKeep = scene.fadeKeep;
					a.fadeBoundaryCompleted = scene.fadeBoundaryCompleted;
					a.from = SceneAnswer::From::Store;
					st->sceneStoreReads.fetch_add(1, std::memory_order_relaxed);
					return a;
				}
			}
			const uint64_t hitsBefore = st->sceneCacheHits.load(std::memory_order_relaxed);
			if (FillScene(*st, seq, &a))
			{
				a.from = SceneAnswer::From::Live;
				if (st->sceneCacheHits.load(std::memory_order_relaxed) == hitsBefore)
					st->sceneLiveFills.fetch_add(1, std::memory_order_relaxed);
				return a;
			}
			st->sceneUnknown.fetch_add(1, std::memory_order_relaxed);
			return a;
		}

		SceneCounters SkeletonModule::SceneCountersOf(const void* host) const
		{
			SceneCounters c;
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
			{
				c.published = st->scenePublished.load(std::memory_order_relaxed);
				c.alreadyPresent = st->sceneAlready.load(std::memory_order_relaxed);
				c.notReady = st->sceneNotReady.load(std::memory_order_relaxed);
				c.storeReads = st->sceneStoreReads.load(std::memory_order_relaxed);
				c.liveFills = st->sceneLiveFills.load(std::memory_order_relaxed);
				c.cacheHits = st->sceneCacheHits.load(std::memory_order_relaxed);
				c.fadeRunRebuilt = st->sceneRunRebuilt.load(std::memory_order_acquire);
				c.fadeRunReduced = st->sceneRunReduced.load(std::memory_order_acquire);
				c.fadeRunRebuildUsTotal = st->sceneRunRebuildUsTotal.load(std::memory_order_relaxed);
				c.fadeRunRebuildUsMax = st->sceneRunRebuildUsMax.load(std::memory_order_relaxed);
				c.fadeRunRebuildUsLast = st->sceneRunRebuildUsLast.load(std::memory_order_relaxed);
				c.fadePartial = st->sceneFadePartial.load(std::memory_order_relaxed);
				c.unknown = st->sceneUnknown.load(std::memory_order_relaxed);
				c.confirmed = st->sceneConfirmed.load(std::memory_order_relaxed);
				c.provisional = st->sceneProvisional.load(std::memory_order_relaxed);
				c.reprimes = st->sceneReprimes.load(std::memory_order_relaxed);
				c.republished = st->sceneRepublished.load(std::memory_order_relaxed);
				c.provisionalCutWithdrawn = st->sceneProvisionalCutWithdrawn.load(std::memory_order_relaxed);
				c.late = st->sceneLate.load(std::memory_order_relaxed);
				c.lateGap = st->sceneLateGap.load(std::memory_order_relaxed);
				c.noGrid = st->sceneNoGrid.load(std::memory_order_relaxed);
			}
			return c;
		}

		// =========================================================================

		void SkeletonModule::OnAfterPresent(RE::FrameContext& c, RE::PresentContext& p)
		{
			// fx/dv-frame-quiet (refs/121): the frame's native GPU work VP deferred (the monitor's tile pass + copy, the hooks' copies)
			// is issued here, after the submit and outside libplacebo's frame, for every host and before any early return below.
			FrameQuiet::Deferred::EndThisFrame();
			if (c.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(c.host))
			{
				if (p.presenter != nullptr && records_.Find(c.host))
				{
					if (p.presenter->spareSlotMs.load(std::memory_order_relaxed) != 0.0)
						p.presenter->spareSlotMs.store(0.0, std::memory_order_release);
					if (p.presenter->overloadArbiterConnected)
						p.presenter->SyncOverloadState(false, true);
				}
				Vpv::Capture::SourcePlanes::EndSlot(c.host);
				return;
			}
			RecordRenderTid(c.host);
			const std::shared_ptr<HostRecord> rec = records_.Find(c.host);
			const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			if (c.seq > 0)
				if (const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr)
				{
					// QKP B: the presented source seq (a repeat re-presents the same seq: only a forward move counts), with or without the lane.
					const uint64_t pseq = static_cast<uint64_t>(c.seq);
					if (pseq > mhq->lastPresentedSeq.load(std::memory_order_relaxed))
					{
						mhq->lastPresentedSeq.store(pseq, std::memory_order_relaxed);
						mhq->memo->NotePresented(pseq);
					}
				}
			if (!st || !st->active.load(std::memory_order_acquire) || c.seq <= 0)
			{
				// W23-SK-H4 + W4-1 + D1 #3: if the lane is inactive, disconnect the arbiter and clear
				// any stale Presenter::spareSlotMs published before AnalysisLane turned off on VP-V.
				if (p.presenter != nullptr)
				{
					if (!st || !st->active.load(std::memory_order_acquire))
						p.presenter->spareSlotMs.store(0.0, std::memory_order_release);
					p.presenter->SyncOverloadState(false, true);
				}
				Vpv::Capture::SourcePlanes::EndSlot(c.host);
				return;
			}
			if (st->resetSparePending.exchange(false, std::memory_order_acq_rel))
			{
				st->spare.Reset();
				st->spare.SetBudget(0.0, 0.0);
				st->budgetFeed.ResetSource(p.presenter);
				st->overload.Reset();
				st->lastOverloadSeq = 0;
				st->lastOverloadFillNotice.clear();
				st->lastRenderBeginSeq = 0;
				st->lastPostSubmitGapSeq = 0;
				st->lastPostSubmitGapMs = 0.0;
				if (p.presenter != nullptr)
					p.presenter->SyncOverloadState(false, true);
			}
			const VpSkeleton::SpareTrigger trigger = p.kind == RE::AfterPresentKind::AfterLastExtra ? VpSkeleton::SpareTrigger::AfterLastExtra :
				p.kind == RE::AfterPresentKind::NoExtras ? VpSkeleton::SpareTrigger::PostPresentNoExtras : VpSkeleton::SpareTrigger::BeforeDequeueWait;
			Vpv::Skeleton::SlotPresentFacts spareFacts = Vpv::Skeleton::FactsOf(c, p, trigger, st->timing.lastRenderOnlyMs, st->periodMs);
			double preSpentMs = 0.0;
			if (c.seq > 0 && st->lastPostSubmitGapSeq == static_cast<uint64_t>(c.seq) &&
				std::isfinite(st->lastPostSubmitGapMs) && st->lastPostSubmitGapMs > 0.0)
			{
				preSpentMs = st->lastPostSubmitGapMs;
			}
			if (c.seq > 0 && st->lastRenderBeginSeq == c.seq)
			{
				const uint64_t nowPresentUs = nowUs_();
				if (nowPresentUs > st->renderBeginUs)
				{
					const double cycleElapsedMs = static_cast<double>(nowPresentUs - st->renderBeginUs) / 1000.0;
					const double renderPartMs = (std::isfinite(spareFacts.renderMs) && spareFacts.renderMs > 0.0)
						? spareFacts.renderMs
						: 0.0;
					if (cycleElapsedMs > renderPartMs)
						preSpentMs = (std::max)(preSpentMs, cycleElapsedMs - renderPartMs);
				}
			}
			if (p.presenter != nullptr && p.presenter->spareBacklogDrain)
			{
				const double drainHoldMs = (st->periodMs > 0.0 && std::isfinite(st->periodMs)) ? st->periodMs : 1.0e6;
				preSpentMs = (std::max)(preSpentMs, drainHoldMs);
			}
			spareFacts.preSpentMs = preSpentMs;
			const VpSkeleton::SpareReport r = st->budgetFeed.OnAfterPresent(st->spare, spareFacts, p.presenter);   // S0
			Vpv::Capture::SourcePlanes::EndSlot(c.host);   // CFA-3A R8-M3: the slot has fired; the kept P13 plane views end with it
			if (r.coreDeferred > 0)
				st->overload.NoteCoreDeferred(r.coreDeferred);
			const uint64_t oseq = static_cast<uint64_t>(c.seq);
			// W4-T1-FIX (B-1): SpareHost::Fire returns SpareOutcome::Off whenever WorkCount()==0 (current production state),
			// so never gate OverloadArbiter on r.outcome != Off; deduplicate per distinct presented source frame via lastOverloadSeq.
			if (!p.cadenceRepeat && p.kind != RE::AfterPresentKind::Plain && oseq != st->lastOverloadSeq &&
				r.outcome != VpSkeleton::SpareOutcome::AlreadyRan)
			{
				st->lastOverloadSeq = oseq;
				const double nowMs = (p.now > 0.0 && std::isfinite(p.now))
					? (p.now * 1000.0)
					: (static_cast<double>(nowUs_()) / 1000.0);
				const bool extrasActive = p.presenter != nullptr && p.presenter->extrasConfiguredForArbiter;
				const VpSkeleton::OverloadState ov = st->overload.Step(nowMs, st->budgetFeed.Budget(), extrasActive, st->tdFullTier);
				std::string notice;
				if (st->overload.TakeFillNotice(&notice))
					st->lastOverloadFillNotice = notice;
				const bool fillsAllowed = VpSkeleton::FillAllowed(ov);
				if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
					b->lane.SetOptionalFillsAllowed(fillsAllowed);
				if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(st->host))
					if (mh->memo)
						mh->memo->SetOptionalFillsAllowed(fillsAllowed);
				if (p.presenter != nullptr)
					p.presenter->SyncOverloadState(true, VpSkeleton::ExtrasAllowed(ov));
			}
			if (st->overload.State().step != st->shownOverloadStep || st->overload.FillLine() != st->shownOverloadFillLine)
				Refresh(*st);
		}

	}
}
