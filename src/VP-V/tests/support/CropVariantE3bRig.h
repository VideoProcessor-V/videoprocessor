// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR E3b red-test rig (tests only), shared by CropVariantE3bTests.cpp and RegionCropOwnerE3bTests.cpp: a WARP device, a
// letterboxed 10-bit luma (BTB bars; flat, noisy or edge-replicated bars around one fixed picture) with its 2 x 2 half plane, and
// memos ("sides", one host each) offering P13 with optional real owners (P10 variant owner, kEdgeMap, GPU kBandMemo), a kP1HalfLuma
// view, forwarding stand-ins (a second memo's real product; crop keys optionally declined), counting declines, and a lane-slot
// stand-in (LaneStub: the first G2 source, which is never to answer a crop key; INTEGRATOR AMENDMENT 2).
// Anonymous namespace (as VpLutGpuTestSupport.h, whose WARP fixture it holds): one copy per test file.
#pragma once

#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/VariantKey.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		namespace G = GrainSplit::Gpu;
		namespace R = Vpv::Regions;
		namespace GB = Vpv::GrainBand;
		namespace BM = VpUnit::BandMemo;
		using Reg = VpSkeleton::SkeletonMemo::Registration;
		using VK = VpSkeleton::VariantKey;

		constexpr int kW = 256;
		constexpr int kH = 128;
		constexpr int kBar = 16;     // rows [0, 16) and [112, 128) are bars; the half plane's bars are 8 rows
		constexpr uint64_t kSeqA = 5101u, kSeqB = 5102u, kSeqPad = 5103u;

		// Flat: BTB bars at code 40. Noisy: bars of random codes over the whole 10-bit range (a perturbation any tap reading a bar
		// sees). Replicated: every bar row copies the nearest picture row (what clamp-replicate at the rect edge reads).
		enum class Bars { Flat, Noisy, Replicated };

		// 10-bit codes of a letterboxed luma; the picture rows are identical for every Bars (one seed, picture rows only). `lift`
		// raises the picture rows only (a frame of another light level for the P12 one-pole; 0 = the fixed picture).
		std::vector<int> LetterboxCodes(Bars bars, int lift = 0)
		{
			std::mt19937 rng(77u);
			std::normal_distribution<double> grain(0.0, 2.0);
			std::vector<int> c(static_cast<size_t>(kW) * kH, 40);
			for (int y = kBar; y < kH - kBar; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const double ramp = 300.0 + 4.0 * (x / 16);
					const double texture = ((x / 3 + y / 3) % 2) ? 6.0 : -6.0;
					c[static_cast<size_t>(y) * kW + x] = static_cast<int>(std::lround(ramp + lift + (x > kW / 2 ? texture : 0.0) + grain(rng)));
				}
			std::mt19937 barRng(991u);
			std::uniform_int_distribution<int> barCode(4, 1019);
			for (int y = 0; y < kH; ++y)
			{
				if (y >= kBar && y < kH - kBar)
					continue;
				const int edgeRow = y < kBar ? kBar : kH - kBar - 1;
				for (int x = 0; x < kW; ++x)
				{
					int& v = c[static_cast<size_t>(y) * kW + x];
					if (bars == Bars::Noisy)
						v = barCode(barRng);
					else if (bars == Bars::Replicated)
						v = c[static_cast<size_t>(edgeRow) * kW + x];
				}
			}
			return c;
		}

		std::vector<uint16_t> ToRaw(const std::vector<int>& codes)
		{
			std::vector<uint16_t> raw(codes.size());
			for (size_t i = 0; i < codes.size(); ++i)
				raw[i] = static_cast<uint16_t>(codes[i] << 6);
			return raw;
		}

		// The 2 x 2 box half plane (rounded mean of the codes): the P1 input of the Half bands, the same for every reader. Pairs at
		// even plane pixels (a w x h plane; P-REPAIR B2 tests pass other sizes).
		std::vector<uint16_t> HalfRaw(const std::vector<int>& codes, int w = kW, int h = kH)
		{
			std::vector<uint16_t> raw(static_cast<size_t>(w / 2) * (h / 2));
			for (int y = 0; y < h / 2; ++y)
				for (int x = 0; x < w / 2; ++x)
				{
					const size_t i = static_cast<size_t>(2 * y) * w + 2 * x;
					const int sum = codes[i] + codes[i + 1] + codes[i + w] + codes[i + w + 1];
					raw[static_cast<size_t>(y) * (w / 2) + x] = static_cast<uint16_t>(((sum + 2) / 4) << 6);
				}
			return raw;
		}

		G::ActiveRect LetterboxRect()
		{
			G::ActiveRect r;
			r.x0 = 0;
			r.y0 = kBar;
			r.x1 = kW;
			r.y1 = kH - kBar;
			return r;
		}

		bool SameRect(const G::ActiveRect& a, const G::ActiveRect& b)
		{
			return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
		}

		bool CropIs(const VK& k, int x, int y, int w, int h)
		{
			return k.cropX == static_cast<uint32_t>(x) && k.cropY == static_cast<uint32_t>(y)
				&& k.cropW == static_cast<uint32_t>(w) && k.cropH == static_cast<uint32_t>(h);
		}

		bool NoCropFields(const VK& k)
		{
			return k.cropX == 0u && k.cropY == 0u && k.cropW == 0u && k.cropH == 0u;
		}

		pl_frame LumaFrame(pl_tex luma)
		{
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = luma;
			f.planes[0].components = 1;
			f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			f.repr.sys = PL_COLOR_SYSTEM_BT_709;
			f.repr.levels = PL_COLOR_LEVELS_LIMITED;
			f.repr.bits.sample_depth = 16;
			f.repr.bits.color_depth = 10;
			f.repr.bits.bit_shift = 6;
			f.color = pl_color_space_bt709;
			return f;
		}

		pl_frame Letterboxed(pl_tex luma)
		{
			pl_frame f = LumaFrame(luma);
			f.crop = { 0.0f, static_cast<float>(kBar), static_cast<float>(kW), static_cast<float>(kH - kBar) };
			return f;
		}

		// The raw bytes of a texture (blit to a host-readable copy of the same format).
		std::vector<uint8_t> RawBytes(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsTrue(tex != nullptr && tex->params.blit_src, L"a blittable product texture");
			pl_tex_params rp{};
			rp.w = tex->params.w;
			rp.h = tex->params.h;
			rp.format = tex->params.format;
			rp.host_readable = true;
			rp.blit_dst = true;
			struct ScopedPlTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedPlTex() { if (g && t) pl_tex_destroy(g, &t); }
				ScopedPlTex(const ScopedPlTex&) = delete;
				ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			};
			ScopedPlTex readable{ gpu, pl_tex_create(gpu, &rp) };
			Assert::IsNotNull(readable.t, L"readable copy");
			pl_tex_blit_params bp{};
			bp.src = tex;
			bp.dst = readable.t;
			pl_tex_blit(gpu, &bp);
			std::vector<uint8_t> bytes(static_cast<size_t>(rp.w) * rp.h * tex->params.format->texel_size);
			pl_tex_transfer_params d{};
			d.tex = readable.t;
			d.ptr = bytes.data();
			Assert::IsTrue(pl_tex_download(gpu, &d), L"download");
			return bytes;
		}

		std::vector<float> Floats(pl_gpu gpu, pl_tex tex)
		{
			Assert::IsTrue(tex->params.format->texel_size == 4 && tex->params.format->num_components == 1, L"an R32F product");
			const std::vector<uint8_t> bytes = RawBytes(gpu, tex);
			std::vector<float> v(bytes.size() / sizeof(float));
			std::memcpy(v.data(), bytes.data(), bytes.size());
			return v;
		}

		// 10-bit codes of an r16 output plane.
		std::vector<double> Codes(pl_gpu gpu, pl_tex tex)
		{
			Assert::AreEqual(2, static_cast<int>(tex->params.format->texel_size), L"r16 output");
			const std::vector<uint8_t> bytes = RawBytes(gpu, tex);
			std::vector<double> c(bytes.size() / 2);
			for (size_t i = 0; i < c.size(); ++i)
			{
				uint16_t v = 0;
				std::memcpy(&v, bytes.data() + 2 * i, 2);
				c[i] = v / 64.0;
			}
			return c;
		}

		pl_tex TexOf(const VpSkeleton::AcquireResult& r)
		{
			if (!r.Ok())
				return nullptr;
			return static_cast<pl_tex>(r.gpu.resource != nullptr ? r.gpu.resource : r.gpu.view);
		}

		bool IsBar(int y, int bar, int h) { return y < bar || y >= h - bar; }

		bool NoCutReader(uint64_t, FrameAnalysis::Scene& scene)
		{
			scene = FrameAnalysis::Scene();
			return true;
		}

		struct FrameTex
		{
			uint64_t seq = 0;
			std::vector<int> codes;
			pl_tex luma = nullptr;
			pl_tex half = nullptr;
			int w = kW, h = kH;                 // the plane (P-REPAIR B2: World::FrameOf takes other sizes)
			G::ActiveRect crop = LetterboxRect();   // the P13 offer's crop (the active picture)
		};

		// One memo (its own host) on the shared device: P13 offers, optional owners and stand-ins.
		struct Side
		{
			int hostTag = 0;
			std::unique_ptr<Vpv::Skeleton::OwnerGpuDevice> dev;
			std::unique_ptr<VpSkeleton::SkeletonMemo> memo;
			std::shared_ptr<GB::Counters> band = std::make_shared<GB::Counters>();
			G::VariantOwner p10;
			std::vector<std::pair<uint64_t, pl_tex>> halves;

			void Init(pl_gpu gpu)
			{
				dev = std::make_unique<Vpv::Skeleton::OwnerGpuDevice>(gpu);
				memo = std::make_unique<VpSkeleton::SkeletonMemo>();
				memo->SetHost(&hostTag);
				memo->SetRenderThread(std::this_thread::get_id());
				memo->SetGpuDispatcherPresent(true);
				memo->SetGpuBudget(true, uint64_t(1) << 29);
				memo->SetGpuDevice(dev.get());
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered, L"P13 registered");
			}
			~Side()
			{
				if (memo)
					memo->ReleaseGpuSpots();
				Vpv::Capture::SourcePlanes::Forget(&hostTag);
				if (dev)
					dev->Release();
			}
			void Offer(const FrameTex& f)
			{
				Vpv::Capture::SourcePlaneSet set;
				set.seq = f.seq;
				set.planes = 1;
				set.tex[0] = f.luma;
				set.components[0] = 1;
				set.repr = LumaFrame(f.luma).repr;
				set.crop = { static_cast<float>(f.crop.x0), static_cast<float>(f.crop.y0), static_cast<float>(f.crop.x1),
					static_cast<float>(f.crop.y1) };
				set.sourceBits = 10;
				set.origin = "p-repair e3b crop test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set), L"P13 offer");
				halves.emplace_back(f.seq, f.half);
			}
			void Register(VpSkeleton::ProductId id, const std::string& unit, VpSkeleton::OwnerFill fill)
			{
				Assert::IsTrue(memo->RegisterOwnerFill(id, VpSkeleton::AcquireForm::Gpu, unit, std::move(fill)) == Reg::Registered,
					L"owner fill registered");
			}
			void ServeEdgeMap()
			{
				VpSkeleton::Dims d;
				d.width = kW;
				d.height = kH;
				Register(VpSkeleton::kEdgeMap, R::kEdgeMapUnit, R::MakeEdgeMapOwnerFill(R::EdgeMapFillReserveBytes(d)));
			}
			void ServeBandMemo()
			{
				VpSkeleton::Dims d;
				d.width = kW;
				d.height = kH;
				Register(VpSkeleton::kBandMemo, GB::kBandMemoUnit, GB::MakeBandMemoOwnerFill(GB::BandMemoReserveBytes(d), band));
			}
			// CF-D A: the debander's split needs the shared P11 too (no private tensor); the production owner serves the crop variants
			// and the full-plane sized key from this side's P13.
			void ServeP11()
			{
				Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
			}
			void ServeP10(int w = kW, int h = kH)
			{
				Assert::IsTrue(p10.Register(*memo, w, h) == Reg::Registered, L"P10 variant owner registered");
			}
			// kP1HalfLuma GPU: a view of the offered half plane (the GPU Half band's input).
			void ServeHalfLuma()
			{
				VpSkeleton::OwnerFill f;
				f.view = true;
				f.frameScoped = true;
				f.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					for (const auto& h : halves)
						if (h.first == req.seq)
						{
							out.gpu.resource = const_cast<void*>(static_cast<const void*>(h.second));
							out.gpu.view = out.gpu.resource;
							out.gpu.width = static_cast<uint32_t>(h.second->params.w);
							out.gpu.height = static_cast<uint32_t>(h.second->params.h);
							return true;
						}
					out.declineReason = "test P1: no half plane for this frame";
					return false;
				};
				Register(VpSkeleton::kP1HalfLuma, VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma), std::move(f));
			}
			VpSkeleton::AcquireResult Get(VpSkeleton::ProductId id, uint64_t seq, const VK& key)
			{
				return memo->Acquire(id, seq, VpSkeleton::AcquireForm::Gpu, key);
			}
			uint64_t Fills(VpSkeleton::ProductId id) const { return memo->CountersOf(id).ownerFillCalls; }
		};

		// A view fill on a reader's memo that answers one product from `source`'s real owner. Crop keys are counted; with
		// forwardCrop false they are declined (the c9a7edae8 serving contract: no crop axis).
		struct Forward
		{
			Side* source = nullptr;
			VpSkeleton::ProductId id = VpSkeleton::kNoProduct;
			bool forwardCrop = true;
			int cropAsks = 0;
			VK lastCrop;
			std::vector<VpSkeleton::AcquireResult> held;
		};

		VpSkeleton::OwnerFill ForwardFill(VpSkeleton::OwnerFill base, Forward& fw)
		{
			base.view = true;
			base.frameScoped = true;
			base.reserveBytes = 0;
			base.reserveFor = nullptr;
			base.variantAxes |= VK::kAxisCrop;
			base.fill = [&fw](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				const VK k = req.variant;
				if (k.HasCrop())
				{
					++fw.cropAsks;
					fw.lastCrop = k;
					if (!fw.forwardCrop)
					{
						out.declineReason = "test: c9a7edae8 serving (no crop axis)";
						return false;
					}
				}
				const VpSkeleton::AcquireResult r = fw.source->memo->Acquire(fw.id, req.seq, VpSkeleton::AcquireForm::Gpu, k);
				if (!r.Ok() || !r.gpu.Valid())
				{
					out.declineReason = "test forward: " + fw.source->memo->LastCause(fw.id);
					return false;
				}
				fw.held.push_back(r);
				out.gpu = r.gpu;
				out.gpu.bytes = 0;   // view fill: fw.source owns the GPU allocation (SkeletonAcquire.cpp:672)
				return true;
			};
			return base;
		}

		// A stand-in that serves every axis, COUNTS crop-keyed asks and declines every ask.
		struct Decline
		{
			int cropAsks = 0;
			VK lastCrop;
		};

		VpSkeleton::OwnerFill DeclineFill(Decline& d)
		{
			VpSkeleton::OwnerFill f;
			f.view = true;
			f.frameScoped = true;
			f.variantAxes = VK::kAxisPlane | VK::kAxisSize | VK::kAxisScale | VK::kAxisCodeUnit | VK::kAxisSigma | VK::kAxisPrecision
				| VK::kAxisStage | VK::kAxisCrop | VK::kAxisParam0 | VK::kAxisParam1;
			f.fill = [&d](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				if (req.variant.HasCrop())
				{
					++d.cropAsks;
					d.lastCrop = req.variant;
				}
				out.declineReason = "test: declines every ask";
				return false;
			};
			return f;
		}

		// The lane's slots as the memo's first G2 source (LaneSlotSource, as BindLaneToMemo binds it; no variant predicate, like every
		// product but P10 in SkeletonModule). Its read has NO variant argument, so a crop key that reached it could not be told from
		// the plain one: the product of one unit (the owner) is the only server of a crop key. Asks of `watched` products are counted;
		// `answer` true = Present with `sentinel` (the lane's plain product), false = Absent (the memo goes on to the owner fill).
		// Declare it BEFORE the World: the memo keeps its read until the sides go.
		struct LaneStub
		{
			std::vector<VpSkeleton::ProductId> watched;
			pl_tex sentinel = nullptr;
			bool answer = true;
			std::map<VpSkeleton::ProductId, int> asks;

			void Bind(VpSkeleton::SkeletonMemo& memo)
			{
				VpSkeleton::LaneSlotSource src;
				src.token = this;
				src.read = [this](VpSkeleton::ProductId id, uint64_t, VpSkeleton::AcquireForm, VpSkeleton::LaneSlotSource::Read* out) {
					if (std::find(watched.begin(), watched.end(), id) == watched.end())
						return VpSkeleton::LaneSlotSource::State::NotLaneProduct;
					++asks[id];
					if (!answer || sentinel == nullptr)
						return VpSkeleton::LaneSlotSource::State::Absent;
					out->gpu.resource = const_cast<void*>(static_cast<const void*>(sentinel));   // pl_tex is const (C2440 without it)
					out->gpu.view = out->gpu.resource;
					out->gpu.width = static_cast<uint32_t>(sentinel->params.w);
					out->gpu.height = static_cast<uint32_t>(sentinel->params.h);
					return VpSkeleton::LaneSlotSource::State::Present;
				};
				memo.SetLaneSource(src);
			}
			int Asks(VpSkeleton::ProductId id) const
			{
				const auto it = asks.find(id);
				return it == asks.end() ? 0 : it->second;
			}
			int Total() const
			{
				int n = 0;
				for (const auto& a : asks)
					n += a.second;
				return n;
			}
		};

		// The device, the frames and the memos (released before the device).
		struct World
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			std::vector<std::unique_ptr<FrameTex>> frames;
			std::vector<std::unique_ptr<Side>> sides;

			bool Create()
			{
				if (!fixture.Create())
					return false;
				gpu = fixture.Gpu();
				dispatch = pl_dispatch_create(fixture.Log(), gpu);
				return dispatch != nullptr;
			}
			~World()
			{
				sides.clear();
				for (auto& f : frames)
				{
					if (f->luma)
						pl_tex_destroy(gpu, &f->luma);
					if (f->half)
						pl_tex_destroy(gpu, &f->half);
				}
				if (dispatch)
					pl_dispatch_destroy(&dispatch);
			}
			pl_tex Upload(const std::vector<uint16_t>& raw, int w, int h)
			{
				pl_tex_params p{};
				p.w = w;
				p.h = h;
				p.format = pl_find_named_fmt(gpu, "r16");
				p.sampleable = true;
				p.blit_src = true;
				p.initial_data = raw.data();
				pl_tex t = pl_tex_create(gpu, &p);
				Assert::IsNotNull(t, L"r16 upload");
				return t;
			}
			const FrameTex& Frame(uint64_t seq, Bars bars, int lift = 0)
			{
				frames.push_back(std::make_unique<FrameTex>());
				FrameTex& f = *frames.back();
				f.seq = seq;
				f.codes = LetterboxCodes(bars, lift);
				f.luma = Upload(ToRaw(f.codes), kW, kH);
				f.half = Upload(HalfRaw(f.codes), kW / 2, kH / 2);
				return f;
			}
			// P-REPAIR B2: a frame of the given w x h codes (w, h even) whose P13 offer carries `crop` as the active picture.
			const FrameTex& FrameOf(uint64_t seq, const std::vector<int>& codes, int w, int h, const G::ActiveRect& crop)
			{
				Assert::IsTrue(w % 2 == 0 && h % 2 == 0 && codes.size() == static_cast<size_t>(w) * h, L"FrameOf: an even plane of w x h codes");
				frames.push_back(std::make_unique<FrameTex>());
				FrameTex& f = *frames.back();
				f.seq = seq;
				f.codes = codes;
				f.w = w;
				f.h = h;
				f.crop = crop;
				f.luma = Upload(ToRaw(f.codes), w, h);
				f.half = Upload(HalfRaw(f.codes, w, h), w / 2, h / 2);
				return f;
			}
			Side& AddSide()
			{
				sides.push_back(std::make_unique<Side>());
				sides.back()->Init(gpu);
				return *sides.back();
			}
		};

		struct DebandRun
		{
			VpDebander::Module mod;
			pl_gpu gpu = nullptr;
			explicit DebandRun(pl_gpu g) : gpu(g) {}
			~DebandRun() { mod.Release(gpu); }
			std::vector<double> Apply(World& w, Side& s, const pl_frame& frame, uint64_t seq)
			{
				VpDebander::Params p;
				p.thresholdCodes = Threshold();
				p.colorDepth = 10;
				p.radiusScale = 1.0;
				p.grainGuard = true;
				p.grainSplit = true;
				p.memo = s.memo.get();
				p.sequence = seq;
				pl_frame out{};
				Assert::IsTrue(mod.Apply(w.gpu, w.dispatch, frame, p, out), ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
				return Codes(w.gpu, out.planes[0].texture);
			}
			static double Threshold() { return VpDebander::Strength(8.0, 10, 1.0, true); }
		};

		struct PulseRun
		{
			DetailPulse::Module mod;
			pl_gpu gpu = nullptr;
			explicit PulseRun(pl_gpu g) : gpu(g) {}
			~PulseRun() { mod.Release(gpu); }
			std::vector<double> Apply(World& w, Side& s, pl_tex luma, uint64_t seq, bool letterbox)
			{
				DetailPulse::Params p;
				p.colorDepth = 10;
				p.sequence = seq;
				p.sceneReader = &NoCutReader;
				p.memo = s.memo.get();
				if (letterbox)
					p.picture = { 0.0f, static_cast<float>(kBar) / kH, 1.0f, static_cast<float>(kH - kBar) / kH };
				pl_frame out{};
				Assert::IsTrue(mod.Apply(w.gpu, w.dispatch, LumaFrame(luma), p, out), ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
				return Codes(w.gpu, out.planes[0].texture);
			}
		};

		// Bars of `out` equal the source codes (byte-exact on r16: both are code << 6); the count of differing bar pixels.
		int BarChanges(const std::vector<double>& out, const std::vector<int>& src)
		{
			int changed = 0;
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW && IsBar(y, kBar, kH); ++x)
					changed += out[static_cast<size_t>(y) * kW + x] != static_cast<double>(src[static_cast<size_t>(y) * kW + x]) ? 1 : 0;
			return changed;
		}

		int PictureChanges(const std::vector<double>& out, const std::vector<int>& src)
		{
			int changed = 0;
			for (int y = kBar; y < kH - kBar; ++y)
				for (int x = 0; x < kW; ++x)
					changed += out[static_cast<size_t>(y) * kW + x] != static_cast<double>(src[static_cast<size_t>(y) * kW + x]) ? 1 : 0;
			return changed;
		}
	}
}
