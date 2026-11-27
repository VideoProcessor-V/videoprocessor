#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/PipelineSlots.h>

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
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

		// W4-4: TextureRestore consumes shared P11 (kP11RegionBlockStats: re_s2 = (e1, e2, e3, 0), re_s4.w = N)
		// from SkeletonMemo and holds neutral unit gain when P11 is absent. Mirrors TextureRestoreTests::P11MemoRig.
		struct P11MemoRig
		{
			struct Slot
			{
				uint64_t seq = 0;
				int gw = 0, gh = 0;
				pl_tex s2 = nullptr;
				pl_tex s4 = nullptr;
			};
			pl_gpu gpu = nullptr;
			Vpv::Skeleton::OwnerGpuDevice ownerDev;
			VpSkeleton::SkeletonMemo memo;
			std::vector<Slot> slots;
			int hostTag = 0;

			explicit P11MemoRig(pl_gpu g) : gpu(g), ownerDev(g)
			{
				memo.SetHost(&hostTag);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 28);
				memo.SetGpuDevice(&ownerDev);
				VpSkeleton::OwnerFill fill;
				fill.view = true;
				fill.frameScoped = true;
				fill.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					for (size_t i = slots.size(); i > 0; --i)
					{
						const Slot& sl = slots[i - 1];
						if (sl.seq == req.seq)
						{
							out.gpu.resource = const_cast<void*>(static_cast<const void*>(sl.s2));
							out.gpu.view = const_cast<void*>(static_cast<const void*>(sl.s4));
							out.gpu.width = static_cast<uint32_t>(sl.gw);
							out.gpu.height = static_cast<uint32_t>(sl.gh);
							out.gpu.bytes = 0;
							return true;
						}
					}
					return false;
				};
				const auto reg = memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(fill));
				Assert::IsTrue(reg == VpSkeleton::SkeletonMemo::Registration::Registered, L"P11MemoRig owner fill registration");
			}

			~P11MemoRig()
			{
				memo.ReleaseGpuSpots();
				ownerDev.Release();
				for (Slot& sl : slots)
				{
					if (gpu && sl.s2) pl_tex_destroy(gpu, &sl.s2);
					if (gpu && sl.s4) pl_tex_destroy(gpu, &sl.s4);
				}
			}
			P11MemoRig(const P11MemoRig&) = delete;
			P11MemoRig& operator=(const P11MemoRig&) = delete;

			void Offer(uint64_t seq, const TextureRestoreModel::Image& img)
			{
				const int p11B = RegionEvidence::BlockSizeFor(img.h);
				const RegionEvidence::Grid g = RegionEvidence::MakeGrid(img.w, img.h, p11B);
				const size_t nb = g.Count();
				GrainSplit::Plane pl(img.w, img.h);
				for (int y = 0; y < img.h; ++y)
					for (int x = 0; x < img.w; ++x)
						pl.at(x, y) = img.at(x, y);
				const GrainSplit::Split sp = GrainSplit::Compute(pl, TextureRestore::Scale(img.h), p11B, GrainSplit::Params());
				std::vector<float> s2Buf(nb * 4u, 0.0f), s4Buf(nb * 4u, 0.0f);
				for (size_t i = 0; i < nb; ++i)
				{
					s2Buf[i * 4u + 0u] = static_cast<float>(sp.e1[i]);
					s2Buf[i * 4u + 1u] = static_cast<float>(sp.e2[i]);
					s2Buf[i * 4u + 2u] = static_cast<float>(sp.e3[i]);
					s4Buf[i * 4u + 0u] = 1.0f;
					s4Buf[i * 4u + 2u] = 1.0f;
					s4Buf[i * 4u + 3u] = static_cast<float>(sp.N[i]);
				}
				pl_tex_params tp{};
				tp.w = g.gw; tp.h = g.gh; tp.format = pl_find_named_fmt(gpu, "rgba32f"); tp.sampleable = true;
				tp.initial_data = s2Buf.data();
				pl_tex s2Tex = pl_tex_create(gpu, &tp);
				tp.initial_data = s4Buf.data();
				pl_tex s4Tex = pl_tex_create(gpu, &tp);
				Assert::IsTrue(s2Tex != nullptr && s4Tex != nullptr, L"P11MemoRig texture upload");
				slots.push_back(Slot{ seq, g.gw, g.gh, s2Tex, s4Tex });
			}
		};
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

		// The renderer's own order, pinned in the source: the monitor reads renderImage before the
		// hook, and neither stage is ever given renderImage.
		TEST_METHOD(DetailRestoreSourceResolutionInputOrderInTheRenderer)
		{
			const std::string text = ReadText(RepositoryRoot() + "\\src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			Assert::IsFalse(text.empty(), L"the renderer source");
			// Since M2 (feat/m2-entrance) the stages live in the S1 entrance segment: one stage list in
			// the slot registry's order (re-base, deband, then detail pulse + texture restore), which
			// the render hook calls through entrance.Run AFTER the source-resolution monitor read the
			// original frame. Inside the texture-restore stage, the detail pulse runs before texture
			// restore.
			const std::string segment = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntranceSegment.cpp");
			Assert::IsFalse(segment.empty(), L"the entrance segment source");
			// M2 P4 e-i: the monitor read, the re-base and the stage parameters live in Impl::PlanEntrance
			// (segments/EntrancePlanner.inl), called ONCE from the renderer right after NotifyEntrance and
			// before the entrance hook, so the monitor read still precedes entrance.Run.
			const std::string planner = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl");
			Assert::IsFalse(planner.empty(), L"the entrance planner source");
			// fx/dv-frame-quiet: the monitor read is fed through frameQuiet.Begin (FrameQuiet.h calls monitor.Frame / FrameBegin).
			const size_t monitorRead = planner.find("frameQuiet.Begin(vpv.sourceAnalysis.sourceMonitor, rebaseDispatch, renderImage,");
			const size_t planSite = text.find("PlanEntrance(renderImage, target, image, sourceSequence,");
			const size_t monitor = monitorRead != std::string::npos && planSite != std::string::npos ? planSite : std::string::npos;
			const size_t renderOwned = planSite == std::string::npos ? std::string::npos : text.find("NlsHookRecovery::RenderOwned(", planSite);
			Assert::IsTrue(renderOwned != std::string::npos, L"the planner call comes before the render call");
			// M2 P4 g: the draw (the second RenderOwned lambda, where the entrance hook runs) is Impl::DrawFrame in
			// segments/EntranceHostMembers.inl; the lambda inside the RenderOwned call returns it, so the entrance still runs
			// after the planner call (and the monitor read in it).
			// Stage B Y#4 (retires HA-P4g-S3): the second RenderOwned callback lambda calls Vpv::HostAccess::DrawFrame(*this, ...),
			// defined in segments/EntranceHostMembers.inl, so the entrance still runs strictly after PlanEntrance (and its monitor read).
			const size_t drawCall = renderOwned == std::string::npos ? std::string::npos :
				text.find("return Vpv::HostAccess::DrawFrame(*this, source, destination, parameters, image, sourceSequence,", renderOwned);
			Assert::IsTrue(drawCall != std::string::npos && drawCall > renderOwned && drawCall - renderOwned < 2500,
				L"the render call's draw callback invokes Vpv::HostAccess::DrawFrame");
			const std::string hostMembers = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntranceHostMembers.inl");
			Assert::IsFalse(hostMembers.empty(), L"the entrance host members source");
			const size_t drawFrame = hostMembers.find("bool Vpv::HostAccess::DrawFrame(HostImpl& h,");
			const size_t hookEntrance = monitor == std::string::npos || drawFrame == std::string::npos ? std::string::npos : hostMembers.find("h.entrance.Run(rq, frame);", drawFrame);
			const size_t debandStage = segment.find("void Segment::Deband(StageRun& run, pl_frame& frame)");
			const size_t debander = debandStage == std::string::npos ? std::string::npos : segment.find("debander.Apply(", debandStage);
			const size_t detailStage = segment.find("void Segment::Detail(StageRun& run, pl_frame& frame)");
			const size_t pulse = detailStage == std::string::npos ? std::string::npos : segment.find("detailPulse.Apply(", detailStage);
			const size_t restore = pulse == std::string::npos ? std::string::npos : segment.find("textureRestore.Apply(", pulse);
			Assert::IsTrue(monitor != std::string::npos && hookEntrance != std::string::npos && debander != std::string::npos &&
				pulse != std::string::npos && restore != std::string::npos, L"the calls");
			Assert::IsTrue(debandStage < detailStage && pulse < restore, L"debander stage, then detail pulse, then texture restore");
			Assert::IsTrue(PipelineSlots::Get(PipelineSlots::Id::RepairDeband).order < PipelineSlots::Get(PipelineSlots::Id::RepairTextureRestore).order,
				L"the designed order: deband before the texture-restore stage");
			int calls = 0;
			Assert::IsTrue(text.find("detailPulse.Apply(") == std::string::npos && text.find("textureRestore.Apply(") == std::string::npos,
				L"the host no longer calls the stages itself");
			for (const char* call : { "detailPulse.Apply(", "detailPulse->MeasureAhead(", "textureRestore.Apply(" })
				for (size_t at = segment.find(call); at != std::string::npos; at = segment.find(call, at + 1))
				{
					const std::string statement = segment.substr(at, segment.find(';', at) - at);
					Assert::IsTrue(statement.find("renderImage") == std::string::npos, (L"never given renderImage: " + Wide(statement)).c_str());
					++calls;
				}
			// Each stage's Apply in the segment (on the drawn picture, and on A before a Stage B
			// picture) and on a de-judder extra; MeasureAhead once (the look-ahead).
			Assert::AreEqual(7, calls, L"three Apply calls per stage and one MeasureAhead");
		}

		// M2 P4 e-i (prep 93 s3 SA5): the detail pulse / texture restore parameters are filled ONLY by the entrance planner
		// (segments/EntrancePlanner.inl). The one other writer is ProcessBAsA, which saves them, overrides the field and the
		// sequence for a B picture and restores them (allowed by name). Any other write to either parameter block, or a
		// non-const reference to it, in the renderer or the segments fails here. The planner also names the reserved TdApply slot.
		TEST_METHOD(DetailRestoreParamsFilledOnlyByThePlanner)
		{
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
			Assert::IsTrue(files.size() > 3, L"the segment sources were found");
			int plannerWrites = 0;
			for (const std::string& file : files)
			{
				std::string text = ReadText(file);
				Assert::IsFalse(text.empty(), Wide("readable: " + file).c_str());
				text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
				const bool isPlanner = file.size() >= 19 && file.compare(file.size() - 19, 19, "EntrancePlanner.inl") == 0;
				// ProcessBAsA's body (the save / override / restore of the parameters) is allowed by name.
				size_t allowBegin = std::string::npos, allowEnd = std::string::npos;
				const size_t processBAsA = text.find("Segment::ProcessBAsA(const pl_frame& rawB");
				if (processBAsA != std::string::npos)
				{
					allowBegin = processBAsA;
					allowEnd = text.find("\n	}\n", processBAsA);
					Assert::IsTrue(allowEnd != std::string::npos, L"ProcessBAsA's end");
				}
				for (const char* name : { "detailPulseParams", "textureRestoreParams" })
				{
					const size_t length = std::strlen(name);
					for (size_t at = text.find(name); at != std::string::npos; at = text.find(name, at + 1))
					{
						if (at > 0 && (std::isalnum(static_cast<unsigned char>(text[at - 1])) != 0 || text[at - 1] == '_'))
							continue;
						if (at > 0 && (text[at - 1] == '.' || text[at - 1] == '>') && text.compare(at + length, 4, " = &") == 0)
							continue;   // b.detailPulseParams = &x binds the pointer, not a write
						const size_t newline = text.rfind('\n', at);
						const size_t lineStart = newline == std::string::npos ? 0 : newline + 1;
						const std::string before = text.substr(lineStart, at - lineStart);
						if (before.find("//") != std::string::npos)
							continue;   // in a comment
						size_t end = at + length;
						const bool declaration = before.find("Params&") != std::string::npos || before.find("Params*") != std::string::npos;
						bool writes = false;
						if (declaration)
							writes = before.find("Params&") != std::string::npos && before.find("const ") == std::string::npos;   // a non-const reference is a write handle (a pointer member is not)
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
						if (!writes)
							continue;
						if (isPlanner) { ++plannerWrites; continue; }
						const bool inProcessBAsA = allowBegin != std::string::npos && at > allowBegin && at < allowEnd;
						Assert::IsTrue(inProcessBAsA, Wide(std::string("the stage parameters are filled only by the planner: ") + name + " in " + file).c_str());
					}
				}
			}
			Assert::IsTrue(plannerWrites >= 4, L"the planner fills both parameter blocks");
			const std::string planner = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl");
			Assert::IsTrue(planner.find("TdApply") != std::string::npos && planner.find("td.delta") != std::string::npos,
				L"the planner names the reserved TdApply position");
			const std::string core = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\CoreSegments.inl");
			Assert::IsTrue(core.find("ResetEntrancePlan();") != std::string::npos, L"the Original switch resets the planner outputs");
		}

		// P4 opus gate MUST-1 (owner E3): the planner stops before the VP-V stages in the Original pathway, so a LIVE switch VP-V -> Original must
		// leave no VP-V work and no stale VP-V state behind. ResetEntrancePlan (called once by the settings seam when Original is
		// selected) reproduces the side effects the pre-P4 Original planner pass had: no source look-ahead walk (sourceAutoActive
		// false: the render loop's AddRef of queued frames and RunAheadWalk read it), the monitor's selection native and its P0 status
		// cleared (no stale "auto" status line), the re-base pause fallback released, the detail pulse / texture restore histories
		// forgotten. CPU pin of the reset's body and of its call on the Original branch; the GPU live-switch run is on tonight's list.
		TEST_METHOD(OriginalLiveSwitchResetsTheEntrancePlanSideEffects)
		{
			const std::string planner = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl");
			const size_t begin = planner.find("void LibplaceboVideoRenderer::Impl::ResetEntrancePlan()");
			Assert::IsTrue(begin != std::string::npos, L"ResetEntrancePlan is defined in the planner file");
			const size_t open = planner.find('{', begin);
			const size_t close = planner.find("\n}", open);
			Assert::IsTrue(open != std::string::npos && close != std::string::npos, L"the reset's body is found");
			const std::string body = planner.substr(open, close - open);
			const char* const required[] = {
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
			};
			for (const char* r : required)
				Assert::IsTrue(body.find(r) != std::string::npos, Wide(std::string("the Original reset does: ") + r).c_str());
			// Owner Ruling G2 (2026-11-24, superseding 2026-11-12 revert) & P-07: PlanEntrance returns immediately on OriginalPathway()
			// BEFORE SRM/re-base, so ResetEntrancePlan() MUST clear sourceAutoActive, reset sourceRebase.SetKernel(-1), and notify
			// sourceMonitor.Discontinuity("original pathway") so RenderLoop's CollectPreviewAhead stops immediately without a spurious walk.
			Assert::IsTrue(body.find("sourceAutoActive.store(false") != std::string::npos &&
				body.find("sourceRebase.SetKernel(-1)") != std::string::npos &&
				body.find("sourceMonitor.Discontinuity(\"original pathway\")") != std::string::npos &&
				body.find("SetSelection(") == std::string::npos,
				L"G2/P-07: ResetEntrancePlan clears sourceAutoActive, rebase kernel, and SRM era on Original switch");
			// Stage B S1/S2: RenderLoop calls Vpv::HostAccess::CollectPreviewAhead, which reads sourceAutoActive.load( in LvrHostAccess.inl.
			const std::string lvr = ReadText(RepositoryRoot() + "\\src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			const std::string hostAccess = ReadText(RepositoryRoot() + "\\src\\VP-V\\host\\LvrHostAccess.inl");
			Assert::IsTrue(lvr.find("Vpv::HostAccess::CollectPreviewAhead(*this,") != std::string::npos &&
				hostAccess.find("sourceAutoActive.load(") != std::string::npos,
				L"the render loop's CollectPreviewAhead adapter reads sourceAutoActive");
			// Called on the Original branch of the settings seam, after the pathway fact is set.
			const std::string core = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\CoreSegments.inl");
			const size_t call = core.find("ResetEntrancePlan();");
			Assert::IsTrue(call != std::string::npos, L"the settings seam calls the reset");
			const size_t branch = core.rfind("if (settings.pipelineOriginalPathway)", call);
			Assert::IsTrue(branch != std::string::npos, L"the reset runs on the Original branch");
			Assert::IsTrue(core.find("\n\t{", branch) < call && core.find("\n\t}", branch) > call, L"the reset is inside the Original branch's block");
		}

		// P5c W1-G: the detail pulse / texture restore read the de-judder's live field under rule R1 (DejudderLiveFieldFor), the
		// debander's condition. Before, the gate lacked the motion_history_fixes clause: with it on, an estimate ahead had moved the
		// live outputs to the next pair while this frame still showed, and the stages read that pair's field. With it off the rule is
		// unchanged (the same four conjuncts), so the output is byte-identical.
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
			// The renderer's block reads the view under R1 and no longer carries the old condition.
			const std::string text = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl");   // P4 e-i: the block moved into Impl::PlanEntrance
			Assert::IsFalse(text.empty(), L"the entrance planner source");
			Assert::IsTrue(text.find("pl_tex field = vectorEstimate.LiveFieldOnVp(pipelineSlots.OriginalPathway(), sourceSequence, activeSettings.motionHistoryFixes);") != std::string::npos,
				L"the detail-restore field gate is R1");
			// W-P5C-01: the gated helper the renderer calls is R1 off the Original pathway (LiveFor with the motion_history_fixes clause).
			const std::string state = ReadText(RepositoryRoot() + "\\src\\VP-V\\modules\\motion\\estimation\\EstimateState.h");
			const size_t helper = state.find("pl_tex LiveFieldOnVp(bool originalPathway, uint64_t sequence, bool motionHistoryFixes) const");
			Assert::IsTrue(helper != std::string::npos, L"the gated detail-restore field helper");
			const size_t bodyEnd = state.find('}', helper);
			Assert::IsTrue(bodyEnd != std::string::npos, L"the helper body");
			const std::string body = state.substr(helper, bodyEnd - helper);
			Assert::IsTrue(body.find("if (originalPathway) return nullptr;") != std::string::npos, L"the Original pathway reads no field");
			Assert::IsTrue(body.find("return LiveFor(sequence, motionHistoryFixes).field;") != std::string::npos,
				L"off the Original pathway the helper is R1 with the motion_history_fixes clause");
			Assert::IsTrue(text.find("motionValidity.Current(dejudderEstimatedEpoch) && sourceSequence != 0)") == std::string::npos,
				L"the old gate is gone");
		}

		// L-B6 audit MUST 1: the scene-judge fallback wiring in the entrance segment. The release of "detail pulse scene judge" belongs in
		// the braced else of "switched off or not applicable" (a brace-less else once ran it every frame and hid the fallback), the engage
		// follows each successful Apply, and a failed Apply releases the stale status.
		TEST_METHOD(SceneJudgeFallbackWiringInTheEntranceSegment)
		{
			const std::string text = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntranceSegment.cpp");
			Assert::IsFalse(text.empty(), L"the entrance segment source");
			for (const char* module : { "detail pulse", "texture restore" })
			{
				const std::string name = module;
				const std::string releaseOff = "host.ReleaseFallback(\"" + name + "\");";
				const std::string releaseJudge = "host.ReleaseFallback(\"" + name + " scene judge\");";
				const std::string engage = "FallbackCatalog::SceneJudgeUnavailable(\"" + name + "\"";
				Assert::IsTrue(text.find(engage) != std::string::npos, L"the judge status is built after Apply");
				// The last plain release of the module id is in the off branch: a brace must open the else before it, and the judge release
				// must follow it before the block closes.
				const size_t off = text.rfind(releaseOff);
				Assert::IsTrue(off != std::string::npos, L"the off-branch release");
				const size_t elseAt = text.rfind("else", off);
				Assert::IsTrue(elseAt != std::string::npos && text.find('{', elseAt) < off, L"the off branch is braced");
				const size_t judgeAt = text.find(releaseJudge, off);
				Assert::IsTrue(judgeAt != std::string::npos && text.find('}', off) > judgeAt, L"the judge release is inside that braced off branch");
				// The failed-Apply branch releases the stale status (engage of the failure comes first).
				const std::string failed = name == "detail pulse" ? "FallbackCatalog::DetailPulseFailed(true" : "FallbackCatalog::TextureRestoreFailed(true";
				const size_t failAt = text.find(failed);
				Assert::IsTrue(failAt != std::string::npos, L"the failure engage");
				const size_t closeAt = text.find('}', failAt);
				const size_t staleRelease = text.find(releaseJudge, failAt);
				Assert::IsTrue(staleRelease != std::string::npos && staleRelease < closeAt, L"a failed Apply releases the scene-judge status");
			}
		}
	};
}
