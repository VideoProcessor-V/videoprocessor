#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/PipelineSlots.h>

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/motion/estimation/EstimateState.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/segments/EntranceSegment.h>

#include <VP-V/tests/support/DetailPulseModel.h>
#include <VP-V/tests/support/TextureRestoreModel.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/tests/support/UniqueTempPath.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// docs/VP-detail-restore.md: the settings (validation, the profile file), and the source-resolution
// input rule (neither stage can change what the detector reads, nor its decision).
namespace DetailRestoreConfigTestsNs
{
	namespace
	{
		std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		bool Valid(const char* key, const char* value)
		{
			return RendererProfileConfig::ProfileSchemaHooks::Validate("input", key, value) ==
				RendererProfileConfig::ProfileSchemaHooks::Verdict::Valid;
		}

		// ---- the source-resolution detector's input -------------------------------------------
		constexpr double kPi = 3.14159265358979323846;
		constexpr int kTile = 256;

		struct Wave { double fx, fy, px, py, amplitude; };

		// A scene mastered at 1080 (half of 2160 lines): waves up to the master's Nyquist.
		std::vector<Wave> MakeScene(unsigned seed)
		{
			std::mt19937 rng(seed);
			std::uniform_real_distribution<double> u(0.0, 1.0);
			std::vector<Wave> waves;
			for (int i = 0; i < 260; ++i)
			{
				const double f = 0.004 * std::pow(0.49 / 0.004, u(rng));
				const double angle = u(rng) * kPi;
				Wave w{ f * std::cos(angle), f * std::sin(angle), u(rng) * 2 * kPi, u(rng) * 2 * kPi, 0.0 };
				w.amplitude = 0.012 / std::sqrt(f);
				waves.push_back(w);
			}
			return waves;
		}

		double CatmullRom(double x)
		{
			x = std::fabs(x);
			return x < 1 ? 1.5 * x * x * x - 2.5 * x * x + 1 : x < 2 ? -0.5 * x * x * x + 2.5 * x * x - 4 * x + 2 : 0.0;
		}

		// A native 4K tile (kTile square) that is a 1080 picture upscaled 2:1 (Catmull-Rom), 10-bit codes in 0..1.
		std::vector<float> UpscaledTile(unsigned seed)
		{
			const double ratio = 0.5;
			const std::vector<Wave> scene = MakeScene(seed);
			const int margin = 4;
			const int mw = static_cast<int>(std::ceil(kTile * ratio)) + 2 * margin;
			const int mx0 = static_cast<int>(std::floor(1000 * ratio)) - margin, my0 = static_cast<int>(std::floor(700 * ratio)) - margin;
			std::vector<double> master(static_cast<size_t>(mw) * mw, 0.45);
			for (int y = 0; y < mw; ++y)
				for (int x = 0; x < mw; ++x)
				{
					double v = 0.45;
					for (const Wave& w : scene)
						v += w.amplitude * std::cos(2 * kPi * (w.fx * (mx0 + x) + w.fy * (my0 + y)) + w.px + w.py);
					master[static_cast<size_t>(y) * mw + x] = v;
				}
			auto resample = [&](const double* src, int stride, double* dst, int dstStride, int origin, int m0) {
				for (int x = 0; x < kTile; ++x)
				{
					const double u = (origin + x + 0.5) * ratio - 0.5 - m0;
					const int c = static_cast<int>(std::floor(u));
					double sum = 0, wsum = 0;
					for (int k = c - 3; k <= c + 4; ++k)
					{
						if (k < 0 || k >= mw) continue;
						const double w = CatmullRom(u - k);
						sum += w * src[static_cast<size_t>(k) * stride];
						wsum += w;
					}
					dst[static_cast<size_t>(x) * dstStride] = wsum != 0 ? sum / wsum : 0;
				}
			};
			std::vector<double> rows(static_cast<size_t>(mw) * kTile), native(static_cast<size_t>(kTile) * kTile);
			for (int y = 0; y < mw; ++y) resample(&master[static_cast<size_t>(y) * mw], 1, &rows[static_cast<size_t>(y) * kTile], 1, 1000, mx0);
			for (int x = 0; x < kTile; ++x) resample(&rows[x], kTile, &native[x], kTile, 700, my0);
			std::vector<float> out(native.size());
			for (size_t i = 0; i < native.size(); ++i)
				out[i] = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, native[i])) * 1023.0) / 1023.0);
			return out;
		}

		std::vector<double> Gaussian(const std::vector<double>& in, double sigma)
		{
			const int radius = static_cast<int>(std::ceil(3.0 * sigma));
			std::vector<double> k(2 * radius + 1);
			double sum = 0;
			for (int i = -radius; i <= radius; ++i) sum += k[i + radius] = std::exp(-0.5 * i * i / (sigma * sigma));
			for (double& v : k) v /= sum;
			std::vector<double> tmp(in.size()), out(in.size());
			for (int y = 0; y < kTile; ++y)
				for (int x = 0; x < kTile; ++x)
				{
					double s = 0;
					for (int i = -radius; i <= radius; ++i)
						s += k[i + radius] * in[static_cast<size_t>(y) * kTile + (std::min)(kTile - 1, (std::max)(0, x + i))];
					tmp[static_cast<size_t>(y) * kTile + x] = s;
				}
			for (int y = 0; y < kTile; ++y)
				for (int x = 0; x < kTile; ++x)
				{
					double s = 0;
					for (int i = -radius; i <= radius; ++i)
						s += k[i + radius] * tmp[static_cast<size_t>((std::min)(kTile - 1, (std::max)(0, y + i))) * kTile + x];
					out[static_cast<size_t>(y) * kTile + x] = s;
				}
			return out;
		}

		// The worst case of either stage on a tile: both detail bands (D1 = Y - G(1.0) Y,
		// D2 = G(1.0) Y - G(2.5) Y) scaled by `gain` (the caps 1.5 and 2.0, or both: 3.0), no gate,
		// no dead zone, no per-tile veto: the most energy the stages could add. Writes a new tile.
		std::vector<float> WorstCaseDetailStage(const std::vector<float>& tile, double gain)
		{
			std::vector<double> y(tile.begin(), tile.end());
			const std::vector<double> g1 = Gaussian(y, 1.0), g2 = Gaussian(g1, std::sqrt(2.5 * 2.5 - 1.0));   // G(2.5) = G(1.0) then this
			std::vector<float> out(tile.size());
			for (size_t i = 0; i < y.size(); ++i)
			{
				const double d1 = y[i] - g1[i], d2 = g1[i] - g2[i];
				const double v = y[i] + (gain - 1.0) * (d1 + d2);
				out[i] = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, v)) * 1023.0) / 1023.0);
			}
			return out;
		}

		// The renderer's order: the monitor reads the frame BEFORE the render hook (re-base ->
		// debander -> detail pulse -> texture restore) runs, and the hook writes new textures.
		struct Rendered
		{
			std::vector<std::vector<float>> monitorInput;   // sourceMonitor.Frame(renderImage)
			std::vector<std::vector<float>> hookOutput;     // what libplacebo scales from
		};

		Rendered RenderModel(const std::vector<std::vector<float>>& original, double stageGain)
		{
			Rendered r;
			r.monitorInput = original;   // captured first
			for (const std::vector<float>& tile : original)
				r.hookOutput.push_back(stageGain > 1.0 ? WorstCaseDetailStage(tile, stageGain) : tile);
			return r;
		}

		SourceResolution::FrameReading Read(const std::vector<std::vector<float>>& tiles)
		{
			std::vector<SourceResolution::Spectrum> spectra(tiles.size());
			for (size_t i = 0; i < tiles.size(); ++i)
			{
				Assert::IsTrue(SourceResolution::Analyse(tiles[i].data(), kTile, kTile, spectra[i], 1023));
				spectra[i].coding = VpUnit::CodingEvidence::MeasureTile(tiles[i].data(), kTile, kTile, 1023);
			}
			SourceResolution::Thresholds t;
			t.codeMaximum = 1023;
			return SourceResolution::ReadFrame(spectra, t);
		}

		bool SameBytes(const std::vector<std::vector<float>>& a, const std::vector<std::vector<float>>& b)
		{
			if (a.size() != b.size()) return false;
			for (size_t i = 0; i < a.size(); ++i)
				if (a[i].size() != b[i].size() || std::memcmp(a[i].data(), b[i].data(), a[i].size() * sizeof(float)) != 0) return false;
			return true;
		}

		// Shared P11 GPU memo test rig (P11TestMemoRig.h, RP-21).
		using VpvTestSupport::P11MemoRig;
	}

	TEST_CLASS(DetailRestoreConfigTests)
	{
	public:
		TEST_METHOD(DetailRestoreKeysValidate)
		{
			for (const char* v : { "on", "off", "On" })
				Assert::IsTrue(Valid("detail_pulse_stabilise", v), Wide(v).c_str());
			for (const char* v : { "auto", "statistical", "1", "" })
				Assert::IsFalse(Valid("detail_pulse_stabilise", v), Wide(v).c_str());
			// detail_pulse_fast (2026-10-18): on (default) / off.
			for (const char* v : { "on", "off", "Off" })
				Assert::IsTrue(Valid("detail_pulse_fast", v), Wide(v).c_str());
			for (const char* v : { "auto", "fast", "1", "" })
				Assert::IsFalse(Valid("detail_pulse_fast", v), Wide(v).c_str());
			Assert::IsTrue(DetailPulse::kDefaultFast && DetailPulse::Params().fast, L"detail_pulse_fast defaults on");
			for (const char* v : { "off", "statistical", "Statistical" })
				Assert::IsTrue(Valid("texture_restore", v), Wide(v).c_str());
			for (const char* v : { "on", "auto", "neural", "" })
				Assert::IsFalse(Valid("texture_restore", v), Wide(v).c_str());
		}

		TEST_METHOD(DetailRestoreCapRangesMatchTheModules)
		{
			Assert::AreEqual(1.0, DetailPulse::kCapMin);
			Assert::AreEqual(1.5, DetailPulse::kCapMax);
			Assert::AreEqual(1.35, DetailPulse::kDefaultCap);
			Assert::AreEqual(1.0, TextureRestore::kCapMin);
			Assert::AreEqual(2.0, TextureRestore::kCapMax);
			Assert::AreEqual(1.5, TextureRestore::kDefaultCap);
			for (const char* v : { "1", "1.00", "1.05", "1.35", "1.5", "1.50" })
				Assert::IsTrue(Valid("detail_pulse_cap", v), Wide(v).c_str());
			for (const char* v : { "0.99", "0", "1.51", "2", "abc", "" })
				Assert::IsFalse(Valid("detail_pulse_cap", v), Wide(v).c_str());
			for (const char* v : { "1", "1.00", "1.5", "1.95", "2", "2.00" })
				Assert::IsTrue(Valid("texture_restore_cap", v), Wide(v).c_str());
			for (const char* v : { "0.99", "2.01", "3", "abc", "" })
				Assert::IsFalse(Valid("texture_restore_cap", v), Wide(v).c_str());
		}

		TEST_METHOD(DetailRestoreKeysLoadFromAProfileFile)
		{
			const VpvTestSupport::ScopedTempFile tempCfg(VpvTestSupport::UniqueTempPath("vp-detail-restore-keys", ".cfg"));
			const std::string& path = tempCfg.path;
			auto loads = [&](const char* body) {
				{
					std::ofstream out(path, std::ios::trunc | std::ios::binary);
					out << "[vprenderer.Default]\n" << body;
				}
				ConfigFile config;
				if (!config.Load(path, ConfigFile::ReadPolicy::Fresh)) return false;
				std::string error;
				return Vpv::SidecarConfig::ValidateVpvConfig(config, error);
			};
			Assert::IsTrue(loads(""), L"no keys");
			Assert::IsTrue(loads("detail_pulse_stabilise: off\ndetail_pulse_cap: 1.2\ntexture_restore: statistical\ntexture_restore_cap: 1.75\n"), L"valid keys");
			Assert::IsFalse(loads("detail_pulse_cap: 9.9\n"), L"negative control: out-of-range detail_pulse_cap rejected");
			{
				std::string billExpected;
				Assert::IsFalse(RendererProfileConfig::ValidateProfileSetting("input", "detail_pulse_stabilise", "off", billExpected),
					L"Bill purity negative control: Bill's input validator must not accept VP-V detail_pulse_stabilise");
			}
		}

		// Owner requirement: the stages cannot change what the source-resolution detector reads.
		// The renderer takes the monitor's input (renderImage) before the render hook; the hook's
		// stages write to new textures. Drive the real DetailPulse::Module and TextureRestore::Module
		// on a pl_frame and assert the input pl_tex handle and pixels stay bit-identical while
		// distinct modified output textures are returned.
		BEGIN_TEST_METHOD_ATTRIBUTE(DetailRestoreSourceResolutionInputUnchanged)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailRestoreSourceResolutionInputUnchanged)
		{
			std::vector<std::vector<float>> original;
			for (unsigned seed = 1; seed <= 4; ++seed) original.push_back(UpscaledTile(seed));
			const int W = 2 * kTile;
			std::vector<uint16_t> sharp(static_cast<size_t>(W) * W), softened(static_cast<size_t>(W) * W);
			TextureRestoreModel::Image sharpImg(W, W), softenedImg(W, W);
			for (int q = 0; q < 4; ++q)
			{
				const int ox = (q % 2) * kTile, oy = (q / 2) * kTile;
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
					{
						const double code = std::min(1023.0, std::max(0.0, static_cast<double>(original[q][static_cast<size_t>(y) * kTile + x]) * 1023.0));
						// Frame 1 carries extra zero-mean fine-band (D1) detail with identical low/mid band; frame 2 is the pure
						// upscaled picture so DetailPulse/TextureRestore keep the reference (no low-band or mid-loss restart) and lift frame 2.
						const double fineDetail = 24.0 * std::sin(1.7 * (ox + x)) * std::cos(1.7 * (oy + y));
						const double sharpCode = std::min(1023.0, std::max(0.0, code + fineDetail));
						const long sharpQ = std::lround(sharpCode);
						const long softQ = std::lround(code);
						sharp[static_cast<size_t>(oy + y) * W + ox + x] = static_cast<uint16_t>(sharpQ) << 6;
						softened[static_cast<size_t>(oy + y) * W + ox + x] = static_cast<uint16_t>(softQ) << 6;
						sharpImg.at(ox + x, oy + y) = static_cast<double>(sharpQ);
						softenedImg.at(ox + x, oy + y) = static_cast<double>(softQ);
					}
			}
			struct ScopedDispatch
			{
				pl_dispatch d = nullptr;
				explicit ScopedDispatch(pl_dispatch dp) : d(dp) {}
				~ScopedDispatch() { if (d) pl_dispatch_destroy(&d); }
				ScopedDispatch(const ScopedDispatch&) = delete;
				ScopedDispatch& operator=(const ScopedDispatch&) = delete;
			};
			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				ScopedTex(pl_gpu gpu_, pl_tex tex_) : g(gpu_), t(tex_) {}
				~ScopedTex() { if (g && t) pl_tex_destroy(g, &t); }
				ScopedTex(const ScopedTex&) = delete;
				ScopedTex& operator=(const ScopedTex&) = delete;
			};
			struct ScopedPulse
			{
				pl_gpu g = nullptr;
				DetailPulse::Module m;
				explicit ScopedPulse(pl_gpu gpu_) : g(gpu_) {}
				~ScopedPulse() { if (g) m.Release(g); }
				ScopedPulse(const ScopedPulse&) = delete;
				ScopedPulse& operator=(const ScopedPulse&) = delete;
			};
			struct ScopedRestore
			{
				pl_gpu g = nullptr;
				TextureRestore::Module m;
				explicit ScopedRestore(pl_gpu gpu_) : g(gpu_) {}
				~ScopedRestore() { if (g) m.Release(g); }
				ScopedRestore(const ScopedRestore&) = delete;
				ScopedRestore& operator=(const ScopedRestore&) = delete;
			};
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"DetailRestoreSourceResolutionInputUnchanged",
				fixture.Create(),
				"Could not create the libplacebo test device"))
				return;
			pl_gpu gpu = fixture.Gpu();
			ScopedDispatch dispatchGuard(pl_dispatch_create(fixture.Log(), gpu));
			pl_dispatch dispatch = dispatchGuard.d;
			Assert::IsNotNull(dispatch, L"dispatch creation failed");
			pl_fmt r16 = pl_find_named_fmt(gpu, "r16");
			Assert::IsNotNull(r16, L"r16 format unavailable");
			auto makeTex = [&](const uint16_t* data, bool hostReadable) {
				pl_tex_params tp{};
				tp.w = W; tp.h = W; tp.format = r16;
				tp.sampleable = true; tp.blit_src = true; tp.blit_dst = hostReadable; tp.host_readable = hostReadable;
				tp.initial_data = data;
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"r16 texture allocation failed");
				return t;
			};
			auto download = [&](pl_tex tex) {
				ScopedTex stage(gpu, makeTex(nullptr, true));
				pl_tex_blit_params bp{};
				bp.src = tex; bp.dst = stage.t;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> out(static_cast<size_t>(W) * W);
				pl_tex_transfer_params dl{};
				dl.tex = stage.t; dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"r16 readback failed");
				return out;
			};
			auto makeFrame = [&](pl_tex tex) {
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
			};
			ScopedTex frame1Guard(gpu, makeTex(sharp.data(), true));
			ScopedTex frame2Guard(gpu, makeTex(softened.data(), true));
			pl_tex frame1Tex = frame1Guard.t;
			pl_tex frame2Tex = frame2Guard.t;
			const std::vector<uint16_t> beforeBytes = download(frame2Tex);

			std::vector<uint16_t> afterBytes;
			{
				P11MemoRig p11Rig(gpu);
				p11Rig.Offer(1, sharpImg);
				p11Rig.Offer(2, softenedImg);

				ScopedPulse pulseGuard(gpu);
				ScopedRestore restoreGuard(gpu);
				DetailPulse::Module& pulse = pulseGuard.m;
				TextureRestore::Module& restore = restoreGuard.m;
				const VpDetailRestore::SceneReaderFn noCut = [](uint64_t, FrameAnalysis::Scene& s) {
					s = {};
					s.confirmed = true;
					return true;
				};
				DetailPulse::Params dp;
				dp.cap = DetailPulse::kCapMax;
				dp.sourceHz = 23.976;
				dp.sceneReader = noCut;
				TextureRestore::Params tp;
				tp.cap = TextureRestore::kCapMax;
				tp.sourceHz = 23.976;
				tp.sceneReader = noCut;
				tp.memo = &p11Rig.memo;

				// Frame 1 establishes reference detail; Frame 2 triggers real GPU DetailPulse + TextureRestore output.
				dp.sequence = 1; tp.sequence = 1;
				pl_frame p1{}, r1{};
				Assert::IsTrue(pulse.Apply(gpu, dispatch, makeFrame(frame1Tex), dp, p1), Wide(pulse.LastError()).c_str());
				Assert::IsTrue(restore.Apply(gpu, dispatch, p1, tp, r1), Wide(restore.LastError()).c_str());

				dp.sequence = 2; tp.sequence = 2;
				pl_frame in2 = makeFrame(frame2Tex);
				pl_frame p2{}, r2{};
				Assert::IsTrue(pulse.Apply(gpu, dispatch, in2, dp, p2), Wide(pulse.LastError()).c_str());
				Assert::IsTrue(restore.Apply(gpu, dispatch, p2, tp, r2), Wide(restore.LastError()).c_str());

				Assert::IsNotNull(p2.planes[0].texture, L"DetailPulse must return an output texture");
				Assert::IsNotNull(r2.planes[0].texture, L"TextureRestore must return an output texture");
				Assert::IsTrue(p2.planes[0].texture != frame2Tex, L"DetailPulse must write to a distinct output texture");
				Assert::IsTrue(r2.planes[0].texture != frame2Tex, L"TextureRestore must write to a distinct output texture");

				afterBytes = download(frame2Tex);
				const std::vector<uint16_t> outputBytes = download(r2.planes[0].texture);
				Assert::IsTrue(afterBytes == beforeBytes, L"input pl_tex contents must remain bit-identical after both GPU stages");
				Assert::AreEqual(0ull, pulse.SceneMissing(), L"DetailPulse must receive scene verdict without missing fallback");
				Assert::AreEqual(0ull, restore.SceneMissing(), L"TextureRestore must receive scene verdict without missing fallback");
				Assert::AreEqual(2ull, restore.P11EnergyHits(), L"TextureRestore must consume shared P11 band energies for both frames");
				Assert::AreEqual(0ull, restore.P11EnergyFallbacks(), L"TextureRestore must not fall back off shared P11");
				Assert::IsTrue(outputBytes != beforeBytes, L"real GPU stages must produce a modified output frame");
			}

			auto toTiles = [&](const std::vector<uint16_t>& buf) {
				std::vector<std::vector<float>> tiles(4, std::vector<float>(static_cast<size_t>(kTile) * kTile));
				for (int q = 0; q < 4; ++q)
				{
					const int ox = (q % 2) * kTile, oy = (q / 2) * kTile;
					for (int y = 0; y < kTile; ++y)
						for (int x = 0; x < kTile; ++x)
							tiles[q][static_cast<size_t>(y) * kTile + x] = static_cast<float>((buf[static_cast<size_t>(oy + y) * W + ox + x] >> 6) / 1023.0);
				}
				return tiles;
			};
			const SourceResolution::FrameReading before = Read(toTiles(beforeBytes));
			const SourceResolution::FrameReading after = Read(toTiles(afterBytes));
			Assert::AreEqual(before.ratio, after.ratio, 1e-12, L"source-resolution reading on input pl_tex must be unchanged");
		}

		TEST_METHOD(DetailRestoreSourceResolutionInputWorstCaseStillDecides1080)
		{
			std::vector<std::vector<float>> original;
			for (unsigned seed = 1; seed <= 4; ++seed) original.push_back(UpscaledTile(seed));
			const SourceResolution::FrameReading base = Read(original);
			char line[160];
			snprintf(line, sizeof(line), "1080-in-4K reading: ratio %.4f (informative tiles %d)\n", base.ratio, base.informativeTiles);
			Logger::WriteMessage(line);
			Assert::IsTrue(std::fabs(base.ratio - 0.5) < 0.02, L"the synthetic 1080-in-4K frame reads 1080");
			// The detail pulse's own cap (1.5) on both bands, ungated: still 1080.
			const Rendered r = RenderModel(original, DetailPulse::kCapMax);
			const SourceResolution::FrameReading worst = Read(r.hookOutput);
			snprintf(line, sizeof(line), "worst case x%.2f: ratio %.4f\n", DetailPulse::kCapMax, worst.ratio);
			Logger::WriteMessage(line);
			Assert::IsTrue(std::fabs(worst.ratio - base.ratio) < 0.02, L"worst-case detail pulse output changes the decision");
		}

		// Measured finding (the lead replaces the crude model with the real ones): the UNGATED model
		// at texture restore's cap 2.0 (and both stages, 3.0) lifts the 1080 picture's leakage above
		// its Nyquist so far that the detector would read native. The real stages are gated (dead
		// zone, focus gate, per-tile veto), so this bounds nothing by itself; it is why the monitor
		// must keep reading the original frame (DetailRestoreSourceResolutionInputUnchanged and
		// ...InputOrderInTheRenderer pin that).
		TEST_METHOD(DetailRestoreSourceResolutionInputUngatedWorstCaseWouldFlipTheReading)
		{
			std::vector<std::vector<float>> original;
			for (unsigned seed = 1; seed <= 4; ++seed) original.push_back(UpscaledTile(seed));
			for (double gain : { TextureRestore::kCapMax, DetailPulse::kCapMax * TextureRestore::kCapMax })
			{
				const SourceResolution::FrameReading worst = Read(RenderModel(original, gain).hookOutput);
				char line[120];
				snprintf(line, sizeof(line), "ungated worst case x%.2f: ratio %.4f\n", gain, worst.ratio);
				Logger::WriteMessage(line);
				Assert::IsTrue(worst.ratio > 0.9, L"the ungated worst case no longer flips the reading (the model changed?)");
			}
		}

		// The real stages (their CPU reference models, DetailPulseModel / TextureRestoreModel, which
		// mirror the shaders) at their maximum caps, in the renderer's order, on a coded 1080-in-4K
		// sequence whose B-frames lost fine detail (so both stages engage): even if the detector
		// read their output instead of the original, every frame would still read 1080. (The
		// renderer never shows it their output: ...InputUnchanged and ...InputOrderInTheRenderer.)
		TEST_METHOD(DetailRestoreSourceResolutionInputRealStagesStillDecide1080)
		{
			std::vector<std::vector<float>> tiles;
			for (unsigned seed = 1; seed <= 4; ++seed) tiles.push_back(UpscaledTile(seed));
			const SourceResolution::FrameReading base = Read(tiles);
			Assert::IsTrue(std::fabs(base.ratio - 0.5) < 0.02, L"the synthetic 1080-in-4K frame reads 1080");
			// The four tiles as one 2x2 picture (codes), and back.
			const int W = 2 * kTile;
			auto compose = [&](const std::vector<std::vector<float>>& t) {
				GrainModel::Image img(W, W);
				for (int q = 0; q < 4; ++q)
					for (int y = 0; y < kTile; ++y)
						for (int x = 0; x < kTile; ++x)
							img.at((q % 2) * kTile + x, (q / 2) * kTile + y) = 1023.0 * t[q][static_cast<size_t>(y) * kTile + x];
				return img;
			};
			auto split = [&](const std::vector<double>& v) {
				std::vector<std::vector<float>> t(4, std::vector<float>(static_cast<size_t>(kTile) * kTile));
				for (int q = 0; q < 4; ++q)
					for (int y = 0; y < kTile; ++y)
						for (int x = 0; x < kTile; ++x)
						{
							const double c = v[static_cast<size_t>((q / 2) * kTile + y) * W + (q % 2) * kTile + x];
							t[q][static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round((std::min)(1023.0, (std::max)(0.0, c))) / 1023.0);
						}
				return t;
			};
			const GrainModel::Image original = compose(tiles);
			// A coded stand-in: I-frames as mastered, the other frames with part of the fine band
			// gone (a mix towards a 0.8 px blur), as a starved encode's B-frames.
			std::vector<double> blurred;
			{
				std::vector<double> y(original.v.begin(), original.v.end());
				// Gaussian() works on kTile squares: blur each quadrant.
				blurred.assign(y.size(), 0.0);
				for (int q = 0; q < 4; ++q)
				{
					std::vector<double> quad(static_cast<size_t>(kTile) * kTile);
					for (int yy = 0; yy < kTile; ++yy)
						for (int xx = 0; xx < kTile; ++xx)
							quad[static_cast<size_t>(yy) * kTile + xx] = y[static_cast<size_t>((q / 2) * kTile + yy) * W + (q % 2) * kTile + xx];
					const std::vector<double> b = Gaussian(quad, 0.8);
					for (int yy = 0; yy < kTile; ++yy)
						for (int xx = 0; xx < kTile; ++xx)
							blurred[static_cast<size_t>((q / 2) * kTile + yy) * W + (q % 2) * kTile + xx] = b[static_cast<size_t>(yy) * kTile + xx];
				}
			}
			DetailPulseModel::Model pulse;
			DetailPulseModel::Settings ps;
			ps.cap = DetailPulse::kCapMax;
			ps.planeLines = 2160.0;
			ps.sourceHz = 23.976;
			TextureRestoreModel::Model restore;
			TextureRestore::Params tp;
			tp.cap = TextureRestore::kCapMax;
			tp.planeLines = 2160.0;
			tp.sourceHz = 23.976;
			double maxPulse = 1.0, maxChange = 0.0, maxRestoreChange = 0.0, worstShift = 0.0;
			for (int f = 0; f < 12; ++f)
			{
				const bool iFrame = f % 6 == 0;
				GrainModel::Image coded(W, W);
				for (size_t i = 0; i < coded.v.size(); ++i)
					coded.v[i] = std::round(iFrame ? original.v[i] : 0.4 * original.v[i] + 0.6 * blurred[i]);
				const DetailPulseModel::Frame stabilised = pulse.Process(coded, static_cast<uint64_t>(f + 1), ps);
				maxPulse = (std::max)(maxPulse, (std::max)(stabilised.g1, stabilised.g2));
				TextureRestoreModel::Image in(W, W);
				in.v.assign(stabilised.out.v.begin(), stabilised.out.v.end());
				tp.sequence = static_cast<uint64_t>(f + 1);
				const TextureRestoreModel::Image out = restore.Frame(in, tp);
				for (size_t i = 0; i < out.v.size(); ++i)
				{
					maxChange = (std::max)(maxChange, std::fabs(out.v[i] - coded.v[i]));
					maxRestoreChange = (std::max)(maxRestoreChange, std::fabs(out.v[i] - in.v[i]));
				}
				const SourceResolution::FrameReading codedReading = Read(split(coded.v));
				const SourceResolution::FrameReading staged = Read(split(out.v));
				char line[200];
				snprintf(line, sizeof(line), "frame %d (%s): coded ratio %.4f, after both stages %.4f, pulse gains %.3f / %.3f\n",
					f, iFrame ? "I" : "B", codedReading.ratio, staged.ratio, stabilised.g1, stabilised.g2);
				Logger::WriteMessage(line);
				worstShift = (std::max)(worstShift, std::fabs(staged.ratio - codedReading.ratio));
				Assert::IsTrue(std::fabs(codedReading.ratio - 0.5) < 0.02, L"the coded frame reads 1080");
				Assert::IsTrue(std::fabs(staged.ratio - 0.5) < 0.02, L"the real stages' output would still read 1080");
			}
			char line[160];
			snprintf(line, sizeof(line), "max pulse gain %.3f, max code change %.2f, max restore change %.2f, worst ratio shift %.4f\n",
				maxPulse, maxChange, maxRestoreChange, worstShift);
			Logger::WriteMessage(line);
			Assert::IsTrue(maxPulse > 1.05, L"the detail pulse engaged (the check exercised the stage)");
			Assert::IsTrue(maxRestoreChange > 1e-3, L"TextureRestore must independently modify the picture");
		}

		std::string ReadText(const std::string& path)
		{
			std::ifstream in(path, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}

		std::string RepositoryRoot()
		{
			std::string root = __FILE__;
			std::replace(root.begin(), root.end(), '/', '\\');
			root.resize(root.rfind("\\src\\VP-V\\tests\\"));
			return root;
		}

		// RP-15 + Audit HIGH #8: Behavioral verification of EntranceSegment::Plan ordering (Rebase -> Deband -> Detail
		// on VP-V, empty on Original) paired with host/segment call-order wiring invariants.
		TEST_METHOD(DetailRestoreSourceResolutionInputOrderInTheRenderer)
		{
			// 1. Behavioral EntranceSegment::Plan ordering on VP-V vs Original pathway.
			PipelineSlots::Registry reg;
			reg.SetComponent(PipelineSlots::Id::ScalingRebase, true);
			reg.SetEnabled(PipelineSlots::Id::ScalingRebase, true);
			reg.SetComponent(PipelineSlots::Id::RepairDeband, true);
			reg.SetEnabled(PipelineSlots::Id::RepairDeband, true);
			reg.SetComponent(PipelineSlots::Id::RepairTextureRestore, true);
			reg.SetEnabled(PipelineSlots::Id::RepairTextureRestore, true);
			const std::vector<EntranceSegment::Stage> vpPlan = EntranceSegment::Plan(reg);
			auto idxOf = [&](EntranceSegment::Stage s) {
				const auto it = std::find(vpPlan.begin(), vpPlan.end(), s);
				return it == vpPlan.end() ? size_t(-1) : static_cast<size_t>(it - vpPlan.begin());
			};
			const size_t iRebase = idxOf(EntranceSegment::Stage::Rebase);
			const size_t iDeband = idxOf(EntranceSegment::Stage::Deband);
			const size_t iDetail = idxOf(EntranceSegment::Stage::Detail);
			Assert::IsTrue(iRebase != size_t(-1) && iDeband != size_t(-1) && iDetail != size_t(-1) &&
				iRebase < iDeband && iDeband < iDetail,
				L"EntranceSegment::Plan orders Rebase -> Deband -> Detail");

			reg.ApplyOriginalPathway();
			Assert::IsTrue(EntranceSegment::Plan(reg).empty(),
				L"negative control: Original pathway bypasses all VP-V entrance stages (empty plan)");

			// 2. Host/segment call-order wiring: planner/monitor -> DrawFrame -> entrance.Run -> Deband -> DetailPulse -> TextureRestore.
			const std::string lvr = ReadText(RepositoryRoot() + "\\src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			const std::string hostMembers = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntranceHostMembers.inl");
			const std::string segment = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntranceSegment.cpp");
			Assert::IsFalse(lvr.empty() || hostMembers.empty() || segment.empty(), L"renderer/segment sources readable");
			Assert::IsTrue(lvr.find("VpvHostAccess::DrawFrame(*this,") != std::string::npos, L"LVR calls VpvHostAccess::DrawFrame");
			Assert::IsTrue(lvr.find("detailPulse.Apply(") == std::string::npos && lvr.find("textureRestore.Apply(") == std::string::npos,
				L"host no longer calls detailPulse/textureRestore directly");
			const size_t drawFrame = hostMembers.find("bool VpvHostAccess::DrawFrame(");
			Assert::IsTrue(drawFrame != std::string::npos && hostMembers.find("s.entrance.Run(rq, frame);", drawFrame) != std::string::npos,
				L"DrawFrame invokes entrance.Run");
			const size_t debandStage = segment.find("void Segment::Deband(StageRun& run, pl_frame& frame)");
			const size_t detailStage = segment.find("void Segment::Detail(StageRun& run, pl_frame& frame)");
			const size_t pulse = detailStage == std::string::npos ? std::string::npos : segment.find("detailPulse.Apply(", detailStage);
			const size_t restore = pulse == std::string::npos ? std::string::npos : segment.find("textureRestore.Apply(", pulse);
			Assert::IsTrue(debandStage != std::string::npos && detailStage != std::string::npos &&
				debandStage < detailStage && pulse != std::string::npos && restore != std::string::npos && pulse < restore,
				L"EntranceSegment orders Deband -> DetailPulse -> TextureRestore");
			int calls = 0;
			for (const char* call : { "detailPulse.Apply(", "detailPulse->MeasureAhead(", "textureRestore.Apply(" })
				for (size_t at = segment.find(call); at != std::string::npos; at = segment.find(call, at + 1))
				{
					const std::string statement = segment.substr(at, segment.find(';', at) - at);
					Assert::IsTrue(statement.find("renderImage") == std::string::npos, (L"never given renderImage: " + Wide(statement)).c_str());
					++calls;
				}
			Assert::AreEqual(7, calls, L"three Apply calls per stage and one MeasureAhead in EntranceSegment");
		}

		// M2 P4 e-i + Audit HIGH #8: verify detailPulseParams / textureRestoreParams are written ONLY by
		// EntrancePlanner.inl (plus ProcessBAsA save/restore), and verify safe neutral default contracts.
		TEST_METHOD(DetailRestoreParamsFilledOnlyByThePlanner)
		{
			const DetailPulse::Params dp{};
			Assert::AreEqual(uint64_t(0), dp.sequence);
			Assert::IsNull(dp.field);
			Assert::IsNull(dp.sceneReader);
			Assert::IsFalse(dp.vectorVeto);
			Assert::AreEqual(VpDetailRestore::kDefaultCutSoftReset, dp.softReset);

			const TextureRestore::Params tr{};
			Assert::AreEqual(uint64_t(0), tr.sequence);
			Assert::IsNull(tr.field);
			Assert::IsNull(tr.memo);
			Assert::IsNull(tr.sceneReader);
			Assert::IsFalse(tr.vectorVeto);
			Assert::AreEqual(VpDetailRestore::kDefaultCutSoftReset, tr.softReset);

			std::vector<std::string> files;
			files.push_back(RepositoryRoot() + "\\src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			const std::string folder = RepositoryRoot() + "\\src\\VP-V\\segments";
			WIN32_FIND_DATAA found{};
			const HANDLE search = FindFirstFileA((folder + "\\*").c_str(), &found);
			if (search != INVALID_HANDLE_VALUE)
			{
				do
				{
					const std::string name = found.cFileName;
					const size_t dot = name.find_last_of('.');
					const std::string ext = dot == std::string::npos ? std::string() : name.substr(dot);
					if (ext == ".cpp" || ext == ".h" || ext == ".inl")
						files.push_back(folder + "\\" + name);
				} while (FindNextFileA(search, &found) != 0);
				FindClose(search);
			}
			Assert::IsTrue(files.size() > 3, L"segment sources found");
			int plannerWrites = 0;
			for (const std::string& file : files)
			{
				std::string text = ReadText(file);
				Assert::IsFalse(text.empty(), Wide("readable: " + file).c_str());
				text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
				const bool isPlanner = file.size() >= 19 && file.compare(file.size() - 19, 19, "EntrancePlanner.inl") == 0;
				size_t allowBegin = std::string::npos, allowEnd = std::string::npos;
				const size_t processBAsA = text.find("Segment::ProcessBAsA(const pl_frame& rawB");
				if (processBAsA != std::string::npos)
				{
					allowBegin = processBAsA;
					allowEnd = text.find("\n\t}\n", processBAsA);
					Assert::IsTrue(allowEnd != std::string::npos, L"ProcessBAsA end found");
				}
				for (const char* name : { "detailPulseParams", "textureRestoreParams" })
				{
					const size_t length = std::strlen(name);
					for (size_t at = text.find(name); at != std::string::npos; at = text.find(name, at + 1))
					{
						if (at > 0 && (std::isalnum(static_cast<unsigned char>(text[at - 1])) != 0 || text[at - 1] == '_'))
							continue;
						if (at > 0 && (text[at - 1] == '.' || text[at - 1] == '>') && text.compare(at + length, 4, " = &") == 0)
							continue;
						const size_t newline = text.rfind('\n', at);
						const size_t lineStart = newline == std::string::npos ? 0 : newline + 1;
						const std::string before = text.substr(lineStart, at - lineStart);
						if (before.find("//") != std::string::npos)
							continue;
						size_t end = at + length;
						const bool declaration = before.find("Params&") != std::string::npos || before.find("Params*") != std::string::npos;
						bool writes = false;
						if (declaration)
							writes = before.find("Params&") != std::string::npos && before.find("const ") == std::string::npos;
						else
						{
							while (end < text.size() && (text[end] == '.' || (text[end] == '-' && end + 1 < text.size() && text[end + 1] == '>')))
							{
								end += text[end] == '.' ? 1 : 2;
								while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) != 0 || text[end] == '_')) ++end;
							}
							while (end < text.size() && text[end] == ' ') ++end;
							writes = end + 1 < text.size() && text[end] == '=' && text[end + 1] != '=';
						}
						if (!writes) continue;
						if (isPlanner) { ++plannerWrites; continue; }
						const bool inProcessBAsA = allowBegin != std::string::npos && at > allowBegin && at < allowEnd;
						Assert::IsTrue(inProcessBAsA, Wide(std::string("stage params written outside planner: ") + name + " in " + file).c_str());
					}
				}
			}
			Assert::IsTrue(plannerWrites >= 4, L"EntrancePlanner.inl fills both parameter blocks");
			const std::string planner = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl");
			Assert::IsTrue(planner.find("TdApply") != std::string::npos && planner.find("td.delta") != std::string::npos,
				L"planner names the reserved TdApply position");
			const std::string core = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\CoreSegments.inl");
			Assert::IsTrue(core.find("ResetEntrancePlan();") != std::string::npos, L"Original switch calls ResetEntrancePlan");
		}

		// P4 opus gate MUST-1 + Audit HIGH #8: verify ResetEntrancePlan() clears every VP-V entrance side effect
		// on Original switch (CoreSegments.inl + EntrancePlanner.inl + LvrHostAccess.inl) AND module Forget() resets cleanly.
		TEST_METHOD(OriginalLiveSwitchResetsTheEntrancePlanSideEffects)
		{
			const std::string planner = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl");
			const size_t begin = planner.find("void VpvHostAccess::ImplState::ResetEntrancePlan()");
			Assert::IsTrue(begin != std::string::npos, L"ResetEntrancePlan is defined in EntrancePlanner.inl");
			const size_t open = planner.find('{', begin);
			const size_t close = planner.find("\n}", open);
			Assert::IsTrue(open != std::string::npos && close != std::string::npos, L"ResetEntrancePlan body found");
			const std::string body = planner.substr(open, close - open);
			for (const char* r : {
				"rebaseFactor = rebaseFactorX = 1.0;",
				"rebaseFade = 1.0;",
				"detailPulseRuns = textureRestoreRuns = false;",
				"rebaseP0Status.Clear();",
				"SyncFallback(FallbackCatalog::RebasePaused(false,",
				"detailPulse.Forget();",
				"textureRestore.Forget();",
				"detailPulseAheadSequence = 0;",
				"detailPulseInactive.clear();",
				"textureRestoreInactive.clear();",
			})
				Assert::IsTrue(body.find(r) != std::string::npos, Wide(std::string("ResetEntrancePlan must do: ") + r).c_str());
			Assert::IsTrue(body.find("sourceAutoActive.store(false") != std::string::npos &&
				body.find("sourceRebase.SetKernel(-1)") != std::string::npos &&
				body.find("sourceMonitor.Discontinuity(\"original pathway\")") != std::string::npos &&
				body.find("SetSelection(") == std::string::npos,
				L"G2/P-07: ResetEntrancePlan clears sourceAutoActive, rebase kernel, and SRM era on Original switch");

			const std::string lvr = ReadText(RepositoryRoot() + "\\src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			const std::string hostAccess = ReadText(RepositoryRoot() + "\\src\\VP-V\\host\\LvrHostIngressAndQueue.cpp");
			Assert::IsTrue(lvr.find("VpvHostAccess::CollectPreviewAhead(*this);") != std::string::npos &&
				hostAccess.find("sourceAutoActive.load(") != std::string::npos,
				L"CollectPreviewAhead adapter reads sourceAutoActive");

			const std::string core = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\CoreSegments.inl");
			const size_t call = core.find("ResetEntrancePlan();");
			const size_t branch = call == std::string::npos ? std::string::npos : core.rfind("if (settings.pipelineOriginalPathway)", call);
			Assert::IsTrue(call != std::string::npos && branch != std::string::npos &&
				core.find("\n\t{", branch) < call && core.find("\n\t}", branch) > call,
				L"CoreSegments.inl calls ResetEntrancePlan inside the Original pathway branch");

			DetailPulse::Module dp;
			TextureRestore::Module tr;
			dp.Forget();
			tr.Forget();
			Assert::IsFalse(dp.SceneJudgeUnavailable() || tr.SceneJudgeUnavailable());
			Assert::AreEqual(1.0f, dp.LastHistoryKeep(), 1e-6f);
			Assert::AreEqual(1.0f, tr.LastHistoryKeep(), 1e-6f);
			Assert::AreEqual(uint64_t(0), tr.HistorySequence());
		}

		// P5c W1-G + Audit HIGH #8: verify P3Rules::LiveFor and EstimateState::LiveFieldOnVp on a REAL estimated
		// EstimateState with published forward motion pairs (non-null VP-V positive control vs null on Original
		// and null on ahead-moved live field under motion_history_fixes=true).
		TEST_METHOD(DetailRestoreFieldGateIsTheLiveFieldRuleWithMotionHistoryFixes)
		{
			using R = VpMotion::P3Rules;
			Assert::IsTrue(R::LiveFor(true, 7, 7, true, false, 8), L"motion_history_fixes off: old gate uses live field");
			Assert::IsFalse(R::LiveFor(true, 7, 7, true, true, 8), L"motion_history_fixes on: ahead-moved live field blocked");
			Assert::IsTrue(R::LiveFor(true, 7, 7, true, true, 7), L"motion_history_fixes on: A's own live field used");
			for (int bits = 0; bits < 32; ++bits)
			{
				const bool matcher = (bits & 1) != 0, epoch = (bits & 2) != 0;
				const uint64_t sequence = (bits & 4) ? 7u : 0u;
				const uint64_t estimated = (bits & 8) ? sequence : 6u;
				const uint64_t from = (bits & 16) ? sequence : 9u;
				const bool oldGate = matcher && estimated == sequence && epoch && sequence != 0;
				Assert::AreEqual(oldGate, R::LiveFor(matcher, sequence, estimated, epoch, false, from), L"fixes off == old gate");
			}

			// Real estimated EstimateState with published MotionSegment live fields (no GPU required).
			VpMotion::VectorEngine engine;
			VpMotion::EstimateState<int> state(engine);
			state.dejudder = std::make_unique<Dejudder::MotionWarp>(nullptr, nullptr);
			state.dejudder->SetFieldSource(&state);
			int tags[6] = {};
			const pl_tex field7 = reinterpret_cast<pl_tex>(&tags[0]);
			const pl_tex field8 = reinterpret_cast<pl_tex>(&tags[1]);
			const pl_tex trustTex = reinterpret_cast<pl_tex>(&tags[2]);
			const pl_tex subTex = reinterpret_cast<pl_tex>(&tags[3]);
			const pl_tex grainTex = reinterpret_cast<pl_tex>(&tags[4]);
			const uint64_t epoch = engine.motionValidity.Epoch();

			using SegField = std::remove_cv_t<std::remove_pointer_t<decltype(engine.motionSegment.PeekFrom(VpMotion::Direction::Forward, 0, 0).field)>>;
			engine.motionSegment.Publish(VpMotion::Direction::Forward, 7u, 8u,
				SegField{ 7u, 8u, field7, trustTex, subTex, nullptr, grainTex },
				VpMotion::Source::Matcher, epoch, 0, false);
			state.dejudderEstimatedSequence = 7u;
			state.dejudderEstimatedEpoch = epoch;
			state.dejudderLiveFieldFrom = 7u;

			// Positive control: VP-V pathway on estimated sequence 7 returns the exact published non-null field7!
			Assert::IsTrue(state.LiveFieldOnVp(false, 7u, true) == field7,
				L"positive control: VP-V LiveFieldOnVp returns non-null live field7 for matching estimated sequence");
			Assert::IsTrue(state.LiveFieldOnVp(false, 7u, false) == field7,
				L"positive control: VP-V LiveFieldOnVp (fixes off) returns non-null live field7");
			// Negative controls on the exact same estimated state: Original pathway always returns nullptr.
			Assert::IsNull(state.LiveFieldOnVp(true, 7u, true), L"Original pathway returns null live field (fixes on)");
			Assert::IsNull(state.LiveFieldOnVp(true, 7u, false), L"Original pathway returns null live field (fixes off)");

			// Ahead estimate advances live field to pair (8, 9) while sequence 7 is still displayed:
			engine.motionSegment.Publish(VpMotion::Direction::Forward, 8u, 9u,
				SegField{ 8u, 9u, field8, trustTex, subTex, nullptr, grainTex },
				VpMotion::Source::Matcher, epoch, 0, false);
			state.dejudderLiveFieldFrom = 8u;
			Assert::IsNull(state.LiveFieldOnVp(false, 7u, true),
				L"motion_history_fixes on: rejects ahead-moved live field8 when displaying sequence 7");
			Assert::IsTrue(state.LiveFieldOnVp(false, 7u, false) == field8,
				L"motion_history_fixes off: legacy gate still reads live field8");

			// Planner call-site check: EntrancePlanner.inl invokes vectorEstimate.LiveFieldOnVp (whitespace-normalised for multi-line wrapping).
			const std::string planner = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl");
			std::string compactPlanner;
			compactPlanner.reserve(planner.size());
			for (char ch : planner)
				if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') compactPlanner.push_back(ch);
			Assert::IsTrue(compactPlanner.find("vectorEstimate.LiveFieldOnVp(pipelineSlots.OriginalPathway(),sourceSequence,vpvSettings.motionHistoryFixes)") != std::string::npos,
				L"EntrancePlanner.inl uses LiveFieldOnVp with vpvSettings.motionHistoryFixes");
		}

		// L-B6 audit MUST 1 + Audit HIGH #8: real behavioral test invoking EntranceSegment::Segment::Run (Segment::Detail)
		// to verify failed Apply engages module failure + releases stale scene-judge fallback, and off-branch releases both.
		TEST_METHOD(SceneJudgeFallbackWiringInTheEntranceSegment)
		{
			struct RecordingHost final : EntranceSegment::Host
			{
				FallbackStatus::Registry reg;
				pl_gpu Gpu() const override { return nullptr; }
				pl_dispatch Dispatch() override { return nullptr; }
				void EngageFallback(const std::string& id, const std::string& text) override { reg.Engage(id, text); }
				void ReleaseFallback(const std::string& id) override { reg.Release(id); }
				bool FieldAhead(uint64_t, uint64_t, std::string&) override { return false; }
				Field FieldOf(uint64_t) const override { return {}; }
				NextUpload Next() const override { return {}; }
			};

			PipelineSlots::Registry slots;
			slots.SetEnabled(PipelineSlots::Id::ScalingRebase, false);
			slots.SetEnabled(PipelineSlots::Id::RepairDeband, false);
			slots.SetEnabled(PipelineSlots::Id::ScalingRoute4k, false);
			slots.SetComponent(PipelineSlots::Id::RepairTextureRestore, true);
			slots.SetEnabled(PipelineSlots::Id::RepairTextureRestore, true);

			DetailPulse::Module dp;
			TextureRestore::Module tr;
			DetailPulse::Params dpParams;
			TextureRestore::Params trParams;
			dpParams.sequence = 10u;
			trParams.sequence = 10u;
			bool entranceOnce = false;
			double rebaseF = 1.0, rebaseFX = 1.0, rebaseFrom = 1.0, rebaseFromX = 1.0, debandThr = 0.0;
			bool dpRuns = true, trRuns = true;
			std::string dpInactive, trInactive;
			uint64_t dpAheadSeq = 0;

			EntranceSegment::Bindings b{};
			b.detailPulse = &dp;
			b.textureRestore = &tr;
			b.slots = &slots;
			b.entranceOnceSetting = &entranceOnce;
			b.rebaseFactor = &rebaseF;
			b.rebaseFactorX = &rebaseFX;
			b.rebaseFromFactor = &rebaseFrom;
			b.rebaseFromFactorX = &rebaseFromX;
			b.debandThreshold = &debandThr;
			b.detailPulseParams = &dpParams;
			b.textureRestoreParams = &trParams;
			b.detailPulseRuns = &dpRuns;
			b.textureRestoreRuns = &trRuns;
			b.detailPulseInactive = &dpInactive;
			b.textureRestoreInactive = &trInactive;
			b.detailPulseAheadSequence = &dpAheadSeq;

			RecordingHost host;
			EntranceSegment::Segment seg(host, b);

			// 1. Pre-engage stale scene-judge fallbacks, then run Segment::Detail with dpRuns/trRuns=true and null GPU
			//    (Apply fails -> Segment::Detail engages module failures and releases stale scene-judge statuses!).
			host.reg.Engage("detail pulse scene judge", "stale");
			host.reg.Engage("texture restore scene judge", "stale");
			pl_frame frame{};
			EntranceSegment::Request req{};
			req.path = EntranceSegment::Path::Main;
			req.sequence = 10u;
			req.source = &frame;
			seg.Run(req, frame);

			Assert::IsTrue(host.reg.Engaged("detail pulse"), L"real Segment::Detail engages detail pulse failure on failed Apply");
			Assert::IsFalse(host.reg.Engaged("detail pulse scene judge"), L"real Segment::Detail releases stale detail pulse scene judge on failed Apply");
			Assert::IsTrue(host.reg.Engaged("texture restore"), L"real Segment::Detail engages texture restore failure on failed Apply");
			Assert::IsFalse(host.reg.Engaged("texture restore scene judge"), L"real Segment::Detail releases stale texture restore scene judge on failed Apply");

			// 2. Switch both stages off with stale fallbacks engaged -> real Segment::Detail releases both failure & scene-judge entries.
			host.reg.Engage("detail pulse scene judge", "stale");
			host.reg.Engage("texture restore scene judge", "stale");
			dpRuns = false;
			trRuns = false;
			req.sequence = 11u;
			seg.Run(req, frame);

			Assert::IsFalse(host.reg.Engaged("detail pulse"), L"real Segment::Detail off-branch clears detail pulse failure");
			Assert::IsFalse(host.reg.Engaged("detail pulse scene judge"), L"real Segment::Detail off-branch clears detail pulse scene judge");
			Assert::IsFalse(host.reg.Engaged("texture restore"), L"real Segment::Detail off-branch clears texture restore failure");
			Assert::IsFalse(host.reg.Engaged("texture restore scene judge"), L"real Segment::Detail off-branch clears texture restore scene judge");
			Assert::IsTrue(host.reg.Entries().empty(), L"registry clean after real Segment::Detail off-branch run");
		}
	};
}
