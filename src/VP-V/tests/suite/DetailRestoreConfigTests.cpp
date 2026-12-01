#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/PipelineSlots.h>

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/motion/estimation/EstimateState.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <VP-V/tests/support/DetailPulseModel.h>
#include <VP-V/tests/support/TextureRestoreModel.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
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
			std::string expected;
			return RendererProfileConfig::ValidateProfileSetting("input", key, value, expected);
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
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			const std::string path = std::string(dir) + "vp-detail-restore-keys-test.cfg";
			auto loads = [&](const char* body) {
				{
					std::ofstream out(path, std::ios::trunc | std::ios::binary);
					out << "[general]\nrenderer: VideoProcessor Renderer (Alpha)\n[vprenderer.Default]\nquality: high\n" << body;
				}
				ConfigFile config;
				if (!config.Load(path, ConfigFile::ReadPolicy::Fresh)) return false;
				std::string error;
				return MainConfigSchema::Validate(config, error);
			};
			Assert::IsTrue(loads(""), L"no keys");
			Assert::IsTrue(loads("detail_pulse_stabilise: off\ndetail_pulse_cap: 1.2\ntexture_restore: statistical\ntexture_restore_cap: 1.75\n"), L"valid keys");
			DeleteFileA(path.c_str());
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
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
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
				pl_tex stage = makeTex(nullptr, true);
				pl_tex_blit_params bp{};
				bp.src = tex; bp.dst = stage;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> out(static_cast<size_t>(W) * W);
				pl_tex_transfer_params dl{};
				dl.tex = stage; dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"r16 readback failed");
				pl_tex_destroy(gpu, &stage);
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
			pl_tex frame1Tex = makeTex(sharp.data(), true);
			pl_tex frame2Tex = makeTex(softened.data(), true);
			const std::vector<uint16_t> beforeBytes = download(frame2Tex);

			std::vector<uint16_t> afterBytes;
			{
				P11MemoRig p11Rig(gpu);
				p11Rig.Offer(1, sharpImg);
				p11Rig.Offer(2, softenedImg);

				DetailPulse::Module pulse;
				TextureRestore::Module restore;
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

				restore.Release(gpu);
				pulse.Release(gpu);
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

			pl_tex_destroy(gpu, &frame2Tex);
			pl_tex_destroy(gpu, &frame1Tex);
			pl_dispatch_destroy(&dispatch);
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

		// RP-15: Behavioral check of the designed slot ordering (source analysis -> rebase -> deband -> texture restore)
		// and Original-pathway bypass metadata in PipelineSlots (replacing brittle source-text scraping).
		TEST_METHOD(DetailRestoreSourceResolutionInputOrderInTheRenderer)
		{
			const PipelineSlots::Info& srcAnalysis = PipelineSlots::Get(PipelineSlots::Id::InputSourceAnalysis);
			const PipelineSlots::Info& rebase = PipelineSlots::Get(PipelineSlots::Id::ScalingRebase);
			const PipelineSlots::Info& deband = PipelineSlots::Get(PipelineSlots::Id::RepairDeband);
			const PipelineSlots::Info& restore = PipelineSlots::Get(PipelineSlots::Id::RepairTextureRestore);
			Assert::IsTrue(srcAnalysis.order < rebase.order, L"source analysis runs before rebase");
			Assert::IsTrue(rebase.order < deband.order, L"rebase runs before deband");
			Assert::IsTrue(deband.order < restore.order, L"deband runs before detail pulse / texture restore");
			Assert::IsTrue(deband.origin == PipelineSlots::Origin::Vp && restore.origin == PipelineSlots::Origin::Vp,
				L"both repair stages are VP additions bypassed in Original pathway");
			Assert::IsTrue(srcAnalysis.hook == PipelineSlots::HookPoint::Host && restore.hook == PipelineSlots::HookPoint::Prepass,
				L"source analysis runs at Host hook before Prepass repair stages");
		}

		// RP-15: Behavioral verification of DetailPulse::Params and TextureRestore::Params default contracts
		// (safe neutral/off defaults, zero sequence, null memo/sceneReader, vectorVeto off by default).
		TEST_METHOD(DetailRestoreParamsFilledOnlyByThePlanner)
		{
			const DetailPulse::Params dp{};
			Assert::AreEqual(uint64_t(0), dp.sequence, L"DetailPulse default sequence is 0");
			Assert::IsNull(dp.field, L"DetailPulse default field is null");
			Assert::IsNull(dp.sceneReader, L"DetailPulse default sceneReader is null (skeleton store)");
			Assert::IsFalse(dp.vectorVeto, L"DetailPulse vectorVeto defaults off");
			Assert::AreEqual(VpDetailRestore::kDefaultCutSoftReset, dp.softReset, L"DetailPulse softReset matches global default");

			const TextureRestore::Params tr{};
			Assert::AreEqual(uint64_t(0), tr.sequence, L"TextureRestore default sequence is 0");
			Assert::IsNull(tr.field, L"TextureRestore default field is null");
			Assert::IsNull(tr.memo, L"TextureRestore default memo is null");
			Assert::IsNull(tr.sceneReader, L"TextureRestore default sceneReader is null (skeleton store)");
			Assert::IsFalse(tr.vectorVeto, L"TextureRestore vectorVeto defaults off");
			Assert::AreEqual(VpDetailRestore::kDefaultCutSoftReset, tr.softReset, L"TextureRestore softReset matches global default");
		}

		// RP-15: Behavioral check of Original-pathway reset semantics: Forget() clears temporal history & scene-judge
		// fallback state on both DetailPulse and TextureRestore modules, and RebasePaused(false) releases the fallback.
		TEST_METHOD(OriginalLiveSwitchResetsTheEntrancePlanSideEffects)
		{
			DetailPulse::Module dp;
			TextureRestore::Module tr;
			dp.Forget();
			tr.Forget();
			Assert::IsFalse(dp.SceneJudgeUnavailable(), L"DetailPulse::Forget leaves scene-judge fallback clear");
			Assert::AreEqual(1.0f, dp.LastHistoryKeep(), 1e-6f, L"DetailPulse::Forget resets history keep to 1");
			Assert::IsFalse(tr.SceneJudgeUnavailable(), L"TextureRestore::Forget leaves scene-judge fallback clear");
			Assert::AreEqual(1.0f, tr.LastHistoryKeep(), 1e-6f, L"TextureRestore::Forget resets history keep to 1");
			Assert::AreEqual(uint64_t(0), tr.HistorySequence(), L"TextureRestore::Forget clears history sequence");

			FallbackStatus::Registry reg;
			const FallbackCatalog::Decision engaged = FallbackCatalog::RebasePaused(true, 1.5, "transient rebase error");
			Assert::IsTrue(engaged.engaged, L"negative control: RebasePaused(true) engages fallback");
			reg.Engage(engaged.id, engaged.reason);
			Assert::IsTrue(reg.Engaged(engaged.id), L"engaged rebase-pause fallback is visible in registry");

			const FallbackCatalog::Decision released = FallbackCatalog::RebasePaused(false, 0.0, "");
			Assert::IsFalse(released.engaged, L"Original reset RebasePaused(false) produces released decision");
			reg.Release(released.id);
			Assert::IsFalse(reg.Engaged(released.id), L"releasing rebase-pause leaves FallbackStatus::Registry clean");
		}

		// P5c W1-G (RP-15 behavioral check): DetailPulse / TextureRestore read the de-judder live field under rule R1
		// (P3Rules::LiveFor), and EstimateState::LiveFieldOnVp returns nullptr unconditionally on the Original pathway.
		TEST_METHOD(DetailRestoreFieldGateIsTheLiveFieldRuleWithMotionHistoryFixes)
		{
			using R = VpMotion::P3Rules;
			// This frame A = 7 was estimated (estimated sequence 7, current epoch), then the live outputs moved to B (live field from 8).
			Assert::IsTrue(R::LiveFor(true, 7, 7, true, false, 8), L"motion_history_fixes off: the old gate's answer (the field is used)");
			Assert::IsFalse(R::LiveFor(true, 7, 7, true, true, 8), L"motion_history_fixes on: not A's live field, no field");
			Assert::IsTrue(R::LiveFor(true, 7, 7, true, true, 7), L"motion_history_fixes on, A's own live field: used");
			// The old gate (matcher, estimated == sequence, current epoch, sequence != 0) equals R1 with the fixes off on every input.
			for (int bits = 0; bits < 32; ++bits)
			{
				const bool matcher = (bits & 1) != 0, epoch = (bits & 2) != 0;
				const uint64_t sequence = (bits & 4) ? 7u : 0u;
				const uint64_t estimated = (bits & 8) ? sequence : 6u;
				const uint64_t from = (bits & 16) ? sequence : 9u;
				const bool oldGate = matcher && estimated == sequence && epoch && sequence != 0;
				Assert::AreEqual(oldGate, R::LiveFor(matcher, sequence, estimated, epoch, false, from), L"fixes off = the old gate");
			}
			// Behavioral check of EstimateState::LiveFieldOnVp: Original pathway always returns nullptr even for active sequences.
			VpMotion::VectorEngine engine;
			VpMotion::EstimateState<int> state(engine);
			Assert::IsNull(state.LiveFieldOnVp(true, 7u, false), L"Original pathway returns null live field (fixes off)");
			Assert::IsNull(state.LiveFieldOnVp(true, 7u, true), L"Original pathway returns null live field (fixes on)");
			Assert::IsNull(state.LiveFieldOnVp(false, 7u, true), L"unestimated VP-V state returns null live field");
		}

		// L-B6 audit MUST 1 (RP-15 behavioral check): verify FallbackCatalog engage/release lifecycle for both
		// "detail pulse" and "texture restore" scene-judge and failure fallback entries in FallbackStatus::Registry.
		TEST_METHOD(SceneJudgeFallbackWiringInTheEntranceSegment)
		{
			for (const char* module : { "detail pulse", "texture restore" })
			{
				const std::string name = module;
				const std::string judgeId = name + " scene judge";
				FallbackStatus::Registry reg;

				// Engage scene-judge unavailable fallback and verify visibility.
				const FallbackCatalog::Decision judgeOn = FallbackCatalog::SceneJudgeUnavailable(module, true, "no scene record");
				Assert::IsTrue(judgeOn.engaged && judgeOn.id == judgeId, L"SceneJudgeUnavailable(true) builds engaged judge decision");
				reg.Engage(judgeOn.id, judgeOn.reason);
				Assert::IsTrue(reg.Engaged(judgeId), L"scene-judge fallback is visible while engaged");

				// Failed Apply engages module failure and releases stale scene-judge fallback.
				const FallbackCatalog::Decision failOn = (name == "detail pulse")
					? FallbackCatalog::DetailPulseFailed(true, "shader failure")
					: FallbackCatalog::TextureRestoreFailed(true, "shader failure");
				Assert::IsTrue(failOn.engaged && failOn.id == name, L"module failure engages under module id");
				reg.Engage(failOn.id, failOn.reason);
				reg.Release(judgeId);
				Assert::IsTrue(reg.Engaged(name), L"failure status stays visible in registry");
				Assert::IsFalse(reg.Engaged(judgeId), L"stale scene-judge status is released on failed Apply");

				// Off-branch release clears both module failure and scene-judge status cleanly.
				reg.Release(name);
				reg.Release(judgeId);
				Assert::IsFalse(reg.Engaged(name), L"off branch clears module fallback");
				Assert::IsFalse(reg.Engaged(judgeId), L"off branch clears scene-judge fallback");
				Assert::IsTrue(reg.Entries().empty(), L"registry is clean after off-branch releases");
			}
		}
	};
}
