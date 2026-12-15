// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// P6-IDLE (p3-audit\p6-idle-spec.md, red contract): the repair textures of the debander (deband_vp), the detail pulse
// (detail_pulse_stabilise) and texture restore (texture_restore) are released after the feature has been switched off,
// through one FeatureTextureIdle::Releaser per feature (VpvHostState: debanderIdle, detailPulseIdle, textureRestoreIdle)
// fed with the module's own HoldsTextures(). At c9a7edae8 none of the three modules has HoldsTextures() (the Releaser
// cannot be fed) and nothing but GPU teardown calls their Release(), so ~100 MB at 4K stays allocated after a switch-off.
//
// RepairTextureIdleReleaserTests (CPU): each feature's Releaser, driven with the planner's run flag, releases once after
//   idleSeconds off, doubles its idle time when the feature comes back within thrashWindowSeconds, and never releases a
//   feature that stays on (negative control) or a module that holds nothing.
// RepairTextureIdleGpuTests (GpuWarp): run a module, switch it off (the Releaser reads the real HoldsTextures()), Release,
//   run again: the re-run frame equals a fresh module's first frame byte for byte; HoldsTextures() is false right after
//   Release and true after the next run. Negative controls: switched off without Release the module keeps its textures,
//   and a module that kept its history gives a different frame (so the byte comparison can see stale history).
#include <VP-V/core/vprenderer/FeatureTextureIdle.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/tests/support/TextureRestoreModel.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace RepairTextureIdleTestsNs
{
	// The idle timelines' frame period: an exact binary fraction, so tick * kTick is exact and every release tick derived
	// from the Releaser's settings (ceil(seconds / kTick)) is the exact tick Note() fires on, without rounding slack.
	constexpr double kTick = 1.0 / 8.0;

	int TicksFor(double seconds) { return static_cast<int>(std::ceil(seconds / kTick)); }

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	std::wstring Say(const wchar_t* feature, const wchar_t* what) { return std::wstring(feature) + L": " + what; }

	// ---- CPU: the Releaser of one feature driven with the planner's run flag ----

	// One feature's timeline. `holds` is the module's own HoldsTextures() (false without a device) or the textures a run
	// would have allocated since the last release (no device here); a release calls the module's real Release().
	template <class Module>
	struct IdleTimeline
	{
		Module module;
		FeatureTextureIdle::Releaser idle;   // default settings, as the host's members (extendedRangeIdle)
		bool ranSinceRelease = false;
		int tick = 0, lastOn = -1;
		std::vector<int> releases;

		void Step(bool plannerRuns)
		{
			if (plannerRuns)
			{
				ranSinceRelease = true;
				lastOn = tick;
			}
			const bool holds = ranSinceRelease || module.HoldsTextures();
			if (idle.Note(plannerRuns, holds, tick * kTick))
			{
				releases.push_back(tick);
				module.Release(nullptr);
				ranSinceRelease = false;
			}
			++tick;
		}
		void Run(bool plannerRuns, int ticks)
		{
			for (int i = 0; i < ticks; ++i)
				Step(plannerRuns);
		}
	};

	template <class Module>
	void CheckIdleTimeline(const wchar_t* feature)
	{
		const FeatureTextureIdle::Settings s{};
		const int idleTicks = TicksFor(s.idleSeconds);
		const int thrashTicks = TicksFor(s.thrashWindowSeconds);
		const double doubled = (std::min)(s.maxIdleSeconds, 2.0 * s.idleSeconds);
		const int onTicks = TicksFor(2.0);   // a short stretch on: the feature ran and allocated its textures

		IdleTimeline<Module> t;
		Assert::IsFalse(t.module.HoldsTextures(), Say(feature, L"a module that never ran holds no textures").c_str());

		// On, then off: exactly one release, idleSeconds after the last frame the planner ran the feature.
		t.Run(true, onTicks);
		const int firstOff = t.lastOn;
		t.Run(false, idleTicks + thrashTicks / 2);
		Assert::AreEqual(size_t(1), t.releases.size(), Say(feature, L"switched off: released once").c_str());
		Assert::AreEqual(firstOff + idleTicks, t.releases[0], Say(feature, L"released idleSeconds after the last run").c_str());
		Assert::IsFalse(t.module.HoldsTextures(), Say(feature, L"nothing held after the release").c_str());

		// Back on inside the thrash window (thrashTicks / 2 after the release): the idle time doubles.
		t.Run(true, onTicks);
		Assert::AreEqual(1ull, t.idle.ThrashBackoffs(), Say(feature, L"a return inside the thrash window backs off").c_str());
		Assert::AreEqual(doubled, t.idle.IdleSeconds(), 0.0, Say(feature, L"the idle time doubled").c_str());

		// Off again: the release waits for the doubled idle time, then happens once and only once.
		const int secondOff = t.lastOn;
		t.Run(false, TicksFor(s.maxIdleSeconds) * 2);
		Assert::AreEqual(size_t(2), t.releases.size(), Say(feature, L"off again: one more release, never a repeat").c_str());
		Assert::AreEqual(secondOff + TicksFor(doubled), t.releases[1], Say(feature, L"released after the doubled idle time").c_str());
		Assert::AreEqual(2ull, t.idle.Releases());

		// Negative control: the planner keeps the feature on -> never released, however long.
		IdleTimeline<Module> on;
		on.Run(true, TicksFor(s.maxIdleSeconds) * 3);
		Assert::AreEqual(size_t(0), on.releases.size(), Say(feature, L"a feature that stays on is never released").c_str());
		Assert::AreEqual(0ull, on.idle.Releases());

		// Negative control: never ran (holds nothing) -> nothing to release.
		IdleTimeline<Module> never;
		never.Run(false, TicksFor(s.maxIdleSeconds) * 2);
		Assert::AreEqual(size_t(0), never.releases.size(), Say(feature, L"a module that never ran is never released").c_str());
	}

	// ---- GPU helpers ----

	bool NoCutReader(uint64_t, FrameAnalysis::Scene& scene) { scene = FrameAnalysis::Scene(); return true; }

	// The test device (WARP unless VP_TEST_GPU=hardware); no skeleton store here, so the default scene reader is "no cut".
	struct IdleGpu
	{
		pl_log log = nullptr;
		pl_d3d11 d3d = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		VpDetailRestore::SceneReaderFn prevSceneReader = nullptr;
		bool savedSceneReader = false;
		IdleGpu() = default;
		IdleGpu(const IdleGpu&) = delete;
		IdleGpu& operator=(const IdleGpu&) = delete;
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			log = pl_log_create(PL_API_VER, &lp);
			if (!log) return false;
			std::string name;
			const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			Logger::WriteMessage(("repair texture idle GPU tests on: " + name + "\n").c_str());
			d3d = pl_d3d11_create(log, &params);
			if (!d3d) return false;
			gpu = d3d->gpu;
			dispatch = pl_dispatch_create(log, gpu);
			if (!dispatch) return false;
			prevSceneReader = VpDetailRestore::DefaultSceneReader();
			savedSceneReader = true;
			VpDetailRestore::DefaultSceneReader() = &NoCutReader;
			return true;
		}
		~IdleGpu()
		{
			if (savedSceneReader)
				VpDetailRestore::DefaultSceneReader() = prevSceneReader;
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d) pl_d3d11_destroy(&d3d);
			if (log) pl_log_destroy(&log);
		}
	};

	struct Tex
	{
		pl_gpu gpu = nullptr;
		pl_tex t = nullptr;
		Tex(pl_gpu g, pl_tex tx) : gpu(g), t(tx) {}
		~Tex() { if (gpu && t) pl_tex_destroy(gpu, &t); }
		Tex(const Tex&) = delete;
		Tex& operator=(const Tex&) = delete;
	};

	struct TexSet
	{
		pl_gpu gpu;
		std::vector<pl_tex> texs;
		explicit TexSet(pl_gpu g) : gpu(g) {}
		~TexSet() { for (pl_tex& t : texs) if (t) pl_tex_destroy(gpu, &t); }
		TexSet(const TexSet&) = delete;
		TexSet& operator=(const TexSet&) = delete;
	};

	// The three instances of one GPU check: [0] run, switched off, released, run again; [1] fresh (its first frame is the
	// re-run frame); [2] kept (never released: the stale-history negative control). Released before the device goes.
	template <class Module>
	struct Trio
	{
		pl_gpu gpu;
		Module m[3];
		explicit Trio(pl_gpu g) : gpu(g) {}
		~Trio() { for (Module& x : m) x.Release(gpu); }
		Trio(const Trio&) = delete;
		Trio& operator=(const Trio&) = delete;
	};

	// 10-bit codes in a 16-bit plane (P010-like, bit_shift 6); blit_src so a module that returns its input can be read back.
	pl_tex UploadCodes(pl_gpu gpu, const std::vector<double>& codes, int w, int h)
	{
		std::vector<uint16_t> data(codes.size());
		for (size_t i = 0; i < data.size(); ++i)
			data[i] = static_cast<uint16_t>((std::min)(1023L, (std::max)(0L, std::lround(codes[i]))) << 6);
		pl_tex_params p{};
		p.w = w;
		p.h = h;
		p.format = pl_find_named_fmt(gpu, "r16");
		p.sampleable = true;
		p.blit_src = true;
		p.initial_data = data.data();
		pl_tex tex = pl_tex_create(gpu, &p);
		Assert::IsNotNull(tex, L"upload");
		return tex;
	}

	pl_frame LumaFrame(pl_tex tex)
	{
		pl_frame f{};
		f.num_planes = 1;
		f.planes[0].texture = tex;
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

	// A frame's texture as raw bytes in its own format (bit-exact comparison, whatever the module's output format).
	struct Bytes
	{
		int w = 0, h = 0;
		std::string format;
		std::vector<uint8_t> data;
	};

	Bytes Download(pl_gpu gpu, pl_tex tex)
	{
		Assert::IsNotNull(gpu, L"gpu");
		Assert::IsNotNull(tex, L"output texture");
		Assert::IsNotNull(tex->params.format, L"output texture format");
		Bytes b;
		b.w = tex->params.w;
		b.h = tex->params.h;
		b.format = tex->params.format->name;
		pl_tex_params rp{};
		rp.w = b.w;
		rp.h = b.h;
		rp.format = tex->params.format;
		rp.host_readable = true;
		rp.blit_dst = true;
		Tex readable(gpu, pl_tex_create(gpu, &rp));
		Assert::IsNotNull(readable.t, L"readback texture");
		pl_tex_blit_params bp{};
		bp.src = tex;
		bp.dst = readable.t;
		Assert::IsTrue(tex->params.blit_src && readable.t->params.blit_dst, L"blit to readback texture requires blit_src/blit_dst");
		pl_tex_blit(gpu, &bp);
		b.data.resize(static_cast<size_t>(b.w) * b.h * tex->params.format->texel_size);
		pl_tex_transfer_params d{};
		d.tex = readable.t;
		d.ptr = b.data.data();
		Assert::IsTrue(pl_tex_download(gpu, &d), L"download");
		return b;
	}

	size_t DifferingBytes(const Bytes& a, const Bytes& b)
	{
		size_t n = 0;
		for (size_t i = 0; i < (std::min)(a.data.size(), b.data.size()); ++i)
			n += a.data[i] != b.data[i] ? 1 : 0;
		return n + (std::max)(a.data.size(), b.data.size()) - (std::min)(a.data.size(), b.data.size());
	}

	// A static picture (10-bit codes): gentle gradient plus fine texture in two bands (the detail pulse tests' picture).
	double Picture(double x, double y)
	{
		return 512.0 + 40.0 * std::sin(6.283185307 * x / 211.0) + 40.0 * std::sin(6.283185307 * y / 173.0 + 1.0) +
			10.0 * std::sin(6.283185307 * x / 7.3 + 0.4) * std::sin(6.283185307 * y / 9.1) +
			6.0 * std::sin(6.283185307 * (x + y) / 4.7);
	}

	// Orthonormal 8x8 DCT quantisation (every coefficient but DC to a multiple of q, inter dead zone 1/6), as the detail
	// pulse tests' encoder: a coarse step drops the small coefficients (grain, fine texture) a fine step keeps.
	std::vector<double> Quantise(const std::vector<double>& img, int w, int h, double q)
	{
		double c[8][8];
		for (int u = 0; u < 8; ++u)
			for (int x = 0; x < 8; ++x)
				c[u][x] = (u == 0 ? std::sqrt(1.0 / 8.0) : std::sqrt(2.0 / 8.0)) * std::cos((2 * x + 1) * u * 3.14159265358979 / 16.0);
		std::vector<double> out = img;
		for (int by = 0; by + 8 <= h; by += 8)
			for (int bx = 0; bx + 8 <= w; bx += 8)
			{
				double tmp[8][8], co[8][8];
				for (int y = 0; y < 8; ++y)
					for (int u = 0; u < 8; ++u)
					{
						double a = 0.0;
						for (int x = 0; x < 8; ++x)
							a += c[u][x] * img[static_cast<size_t>(by + y) * w + bx + x];
						tmp[y][u] = a;
					}
				for (int v = 0; v < 8; ++v)
					for (int u = 0; u < 8; ++u)
					{
						double a = 0.0;
						for (int y = 0; y < 8; ++y)
							a += c[v][y] * tmp[y][u];
						const double kept = q * std::floor(std::fabs(a) / q + 1.0 / 6.0);
						co[v][u] = (u == 0 && v == 0) ? a : (a < 0.0 ? -kept : kept);
					}
				for (int v = 0; v < 8; ++v)
					for (int x = 0; x < 8; ++x)
					{
						double a = 0.0;
						for (int u = 0; u < 8; ++u)
							a += c[u][x] * co[v][u];
						tmp[v][x] = a;
					}
				for (int y = 0; y < 8; ++y)
					for (int x = 0; x < 8; ++x)
					{
						double a = 0.0;
						for (int v = 0; v < 8; ++v)
							a += c[v][y] * tmp[v][x];
						out[static_cast<size_t>(by + y) * w + bx + x] = a;
					}
			}
		return out;
	}

	// One coded frame: the picture with fresh grain (seeded), quantised at step q, whole codes.
	std::vector<double> CodedFrame(int w, int h, double q, unsigned seed)
	{
		std::mt19937 rng(seed);
		std::normal_distribution<double> grain(0.0, 2.0);
		std::vector<double> f(static_cast<size_t>(w) * h);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				f[static_cast<size_t>(y) * w + x] = Picture(x + 0.5, y + 0.5) + grain(rng);
		f = Quantise(f, w, h, q);
		for (double& v : f)
			v = std::round((std::max)(0.0, (std::min)(1023.0, v)));
		return f;
	}

	// The history the modules keep: fine frames (the detail pulse tests' I-frame step, 4 codes), then the re-run frame
	// coded coarsely. 32 codes with the 1/6 dead zone zeroes every orthonormal coefficient below ~26.7: the grain and the
	// 6-code texture band (coefficient at most 6 x 8 / 2 = 24), so the coarse frame lacks detail that the history holds
	// and a module that kept its history changes it (the stale-history control), while a first frame restarts.
	constexpr double kFineStep = 4.0, kCoarseStep = 32.0;
	constexpr int kW = 256, kH = 128, kHistory = 6;
	constexpr uint64_t kFirstSequence = 100;

	std::vector<std::vector<double>> PulseFrames()
	{
		std::vector<std::vector<double>> frames;
		for (int k = 0; k < kHistory; ++k)
			frames.push_back(CodedFrame(kW, kH, kFineStep, 31u + static_cast<unsigned>(k)));
		frames.push_back(CodedFrame(kW, kH, kCoarseStep, 31u + static_cast<unsigned>(kHistory)));
		return frames;
	}

	// The shared check. apply(instance, k) runs frame k (sequence kFirstSequence + k) on Trio::m[instance] and returns
	// its output bytes; frames 0..history-1 are the history, frame `history` the re-run frame.
	template <class Module, class ApplyFn>
	void CheckReleaseRoundTrip(pl_gpu gpu, Trio<Module>& trio, int history, ApplyFn apply, const wchar_t* feature)
	{
		Module& released = trio.m[0];
		Module& fresh = trio.m[1];
		Module& kept = trio.m[2];
		const FeatureTextureIdle::Settings s{};
		FeatureTextureIdle::Releaser idle;   // default settings, as the host's members
		Assert::IsFalse(released.HoldsTextures(), Say(feature, L"a module that never ran holds no textures").c_str());

		// On: the planner runs the feature every tick.
		for (int k = 0; k < history; ++k)
		{
			apply(0, k);
			Assert::IsTrue(released.HoldsTextures(), Say(feature, L"a module that ran holds its textures").c_str());
			Assert::IsFalse(idle.Note(true, released.HoldsTextures(), k * kTick), Say(feature, L"never released while on").c_str());
			apply(2, k);
		}

		// Switched off: no Apply; the Releaser reads the module's own HoldsTextures() every tick.
		const int lastOn = history - 1;
		const int idleTicks = TicksFor(s.idleSeconds);
		const int bound = idleTicks + TicksFor(s.thrashWindowSeconds);
		int releasedAfter = -1;
		for (int k = 1; k <= bound && releasedAfter < 0; ++k)
		{
			// Negative control: off without Release, the textures stay (the c9a7 leak the Releaser exists for).
			Assert::IsTrue(released.HoldsTextures(), Say(feature, L"switched off, not released: still holds").c_str());
			if (idle.Note(false, released.HoldsTextures(), (lastOn + k) * kTick))
				releasedAfter = k;
		}
		Assert::AreEqual(idleTicks, releasedAfter, Say(feature, L"the Releaser fires idleSeconds after the last run").c_str());
		Assert::IsTrue(kept.HoldsTextures(), Say(feature, L"the module never released keeps its textures").c_str());

		released.Release(gpu);
		Assert::IsFalse(released.HoldsTextures(), Say(feature, L"nothing held right after Release").c_str());
		for (int k = 1; k <= bound; ++k)
			Assert::IsFalse(idle.Note(false, released.HoldsTextures(), (lastOn + releasedAfter + k) * kTick),
				Say(feature, L"nothing left to release").c_str());
		Assert::AreEqual(1ull, idle.Releases(), Say(feature, L"released once").c_str());

		// Run again (the next source frame): textures recreated, the frame as a fresh module's first frame.
		const Bytes again = apply(0, history);
		Assert::IsTrue(released.HoldsTextures(), Say(feature, L"the next run recreates the textures").c_str());
		Assert::IsFalse(fresh.HoldsTextures(), Say(feature, L"the fresh module holds nothing before its first frame").c_str());
		const Bytes first = apply(1, history);
		const Bytes stale = apply(2, history);
		char text[200];
		snprintf(text, sizeof(text), "%ls: re-run vs fresh first frame: %zu of %zu bytes differ; kept history vs fresh: %zu differ (%s %dx%d)\n",
			feature, DifferingBytes(again, first), first.data.size(), DifferingBytes(stale, first), first.format.c_str(), first.w, first.h);
		Logger::WriteMessage(text);
		Assert::IsTrue(again.w == first.w && again.h == first.h && again.format == first.format, Wide(text).c_str());
		Assert::IsFalse(first.data.empty(), Wide(text).c_str());
		Assert::AreEqual(size_t(0), DifferingBytes(again, first), Say(feature, L"re-run frame == fresh first frame, bit-exact").c_str());
		// Negative control: the history changes this frame, so a release that left stale state would be seen.
		Assert::IsTrue(DifferingBytes(stale, first) > 0, Say(feature, L"control: a module that kept its history differs").c_str());
	}
}

namespace RepairTextureIdleTestsNs
{
	TEST_CLASS(RepairTextureIdleReleaserTests)
	{
	public:
		TEST_METHOD(DebanderIdleReleasesOnceAfterSwitchOffAndBacksOffOnThrash)
		{
			CheckIdleTimeline<VpDebander::Module>(L"deband_vp");
		}

		TEST_METHOD(DetailPulseIdleReleasesOnceAfterSwitchOffAndBacksOffOnThrash)
		{
			CheckIdleTimeline<DetailPulse::Module>(L"detail_pulse_stabilise");
		}

		TEST_METHOD(TextureRestoreIdleReleasesOnceAfterSwitchOffAndBacksOffOnThrash)
		{
			CheckIdleTimeline<TextureRestore::Module>(L"texture_restore");
		}
	};

	TEST_CLASS(RepairTextureIdleGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(DebanderReleaseThenRunMatchesAFreshModuleBitExactly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebanderReleaseThenRunMatchesAFreshModuleBitExactly)
		{
			// The debander's history is its blur-weight hold along the vectors (VpDebanderHookTests): history frames whose
			// left half is an 8-bit staircase in the 10-bit signal (blurred) and right half texture, the content moving
			// 64 px right; the re-run frame is all texture. Held, the columns the banded half moved into keep blurring.
			IdleGpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo test device and dispatch");
			const int W = 512, H = 256, history = 3;
			std::mt19937 rng(9);
			std::normal_distribution<double> noise(0.0, 12.0);
			std::vector<double> half(static_cast<size_t>(W) * H), texture(half.size());
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const size_t i = static_cast<size_t>(y) * W + x;
					texture[i] = std::round(500.0 + noise(rng));
					half[i] = x < W / 2 ? 4.0 * (100 + x / 32) : texture[i];
				}
			TexSet texs(g.gpu);
			texs.texs.push_back(UploadCodes(g.gpu, half, W, H));
			texs.texs.push_back(UploadCodes(g.gpu, texture, W, H));
			std::vector<float> fieldData(static_cast<size_t>(W / 16) * (H / 16) * 4);
			for (size_t i = 0; i < fieldData.size(); i += 4)
			{
				fieldData[i] = 64.0f;
				fieldData[i + 2] = 1.0f;
			}
			pl_tex_params fp{};
			fp.w = W / 16;
			fp.h = H / 16;
			fp.format = pl_find_named_fmt(g.gpu, "rgba32f");
			fp.sampleable = true;
			fp.initial_data = fieldData.data();
			texs.texs.push_back(pl_tex_create(g.gpu, &fp));
			Assert::IsNotNull(texs.texs[2], L"field texture");
			VpDebander::Params params;
			params.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
			params.colorDepth = 10;
			params.radiusScale = 1080.0 / H;
			params.grainGuard = false;
			params.field = texs.texs[2];
			Trio<VpDebander::Module> trio(g.gpu);
			auto apply = [&](int instance, int k) {
				VpDebander::Params p = params;
				p.sequence = kFirstSequence + static_cast<uint64_t>(k);
				pl_frame out{};
				VpDebander::Module& m = trio.m[instance];
				Assert::IsTrue(m.Apply(g.gpu, g.dispatch, LumaFrame(texs.texs[k < history ? 0 : 1]), p, out), Wide(m.LastError()).c_str());
				return Download(g.gpu, out.planes[0].texture);
			};
			CheckReleaseRoundTrip(g.gpu, trio, history, apply, L"deband_vp");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DetailPulseReleaseThenRunMatchesAFreshModuleBitExactly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailPulseReleaseThenRunMatchesAFreshModuleBitExactly)
		{
			IdleGpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo test device and dispatch");
			const std::vector<std::vector<double>> frames = PulseFrames();
			TexSet texs(g.gpu);
			for (const std::vector<double>& f : frames)
				texs.texs.push_back(UploadCodes(g.gpu, f, kW, kH));
			Trio<DetailPulse::Module> trio(g.gpu);
			auto apply = [&](int instance, int k) {
				DetailPulse::Params p;
				p.colorDepth = 10;
				p.sequence = kFirstSequence + static_cast<uint64_t>(k);
				p.sceneReader = &NoCutReader;
				pl_frame out{};
				DetailPulse::Module& m = trio.m[instance];
				Assert::IsTrue(m.Apply(g.gpu, g.dispatch, LumaFrame(texs.texs[k]), p, out), Wide(m.LastError()).c_str());
				return Download(g.gpu, out.planes[0].texture);
			};
			CheckReleaseRoundTrip(g.gpu, trio, kHistory, apply, L"detail_pulse_stabilise");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreReleaseThenRunMatchesAFreshModuleBitExactly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreReleaseThenRunMatchesAFreshModuleBitExactly)
		{
			IdleGpu g;
			Assert::IsTrue(g.Create(), L"Could not create the libplacebo test device and dispatch");
			const std::vector<std::vector<double>> frames = PulseFrames();
			TexSet texs(g.gpu);
			for (const std::vector<double>& f : frames)
				texs.texs.push_back(UploadCodes(g.gpu, f, kW, kH));
			// One P11 memo per instance (as the host's skeleton memo: each sequence offered once per consumer chain).
			VpvTestSupport::P11MemoRig rig0(g.gpu), rig1(g.gpu), rig2(g.gpu);
			VpvTestSupport::P11MemoRig* rigs[3] = { &rig0, &rig1, &rig2 };
			Trio<TextureRestore::Module> trio(g.gpu);
			auto apply = [&](int instance, int k) {
				const uint64_t sequence = kFirstSequence + static_cast<uint64_t>(k);
				TextureRestoreModel::Image img(kW, kH);
				img.v = frames[static_cast<size_t>(k)];
				rigs[instance]->Offer(sequence, img);
				TextureRestore::Params p;
				p.colorDepth = 10;
				p.sequence = sequence;
				p.sceneReader = &NoCutReader;
				p.memo = &rigs[instance]->memo;
				pl_frame out{};
				TextureRestore::Module& m = trio.m[instance];
				Assert::IsTrue(m.Apply(g.gpu, g.dispatch, LumaFrame(texs.texs[k]), p, out), Wide(m.LastError()).c_str());
				return Download(g.gpu, out.planes[0].texture);
			};
			CheckReleaseRoundTrip(g.gpu, trio, kHistory, apply, L"texture_restore");
		}
	};
}
