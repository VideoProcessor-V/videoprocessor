// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>

// Camera consumers, lane A (T15): the rendered-warp VectorField pass (the sigma-delta's vectors to the next frame) with the camera
// labels, run on the GPU with a synthetic motion field and a synthetic P8 label texture (the shader is the product's; the inputs are
// hand-made so every block's expected vector is known). Expected values are taken relative to a no-labels run of the same field, so
// the shift step and the strength scale of today's body do not enter the arithmetic.
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/modules/repair/CameraConsumerInterface.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		constexpr int kW = 64, kH = 48;      // picture: 4 x 3 blocks of 16 px
		constexpr int kBw = 4, kBh = 3;
		constexpr float kShift = 0.5f;
		constexpr float kMinShare = 0.5f;

		// The measured field: every block (4, 2) and trusted, except where a test marks one untrusted.
		constexpr float kVx = 4.0f, kVy = 2.0f;

		float HalfToFloat(uint16_t h)
		{
			const int sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023;
			const float value = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) :
				exponent == 31 ? (mantissa ? NAN : INFINITY) : std::ldexp(static_cast<float>(mantissa | 1024), exponent - 25);
			return sign ? -value : value;
		}

		pl_tex MakeRgba32f(pl_gpu gpu, int w, int h, const std::vector<float>& data)
		{
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmt, L"no rgba32f format");
			pl_tex_params params{};
			params.w = w;
			params.h = h;
			params.format = fmt;
			params.sampleable = true;
			params.initial_data = data.data();
			pl_tex tex = pl_tex_create(gpu, &params);
			Assert::IsNotNull(tex, L"cannot create the texture");
			return tex;
		}

		struct Block { float x = 0, y = 0; bool trusted = true; };
		struct Label { float mx = 0, my = 0, residual = 0; int code = 0; };   // code & 3: 1 = Camera, 3 = Hold

		struct Out
		{
			bool ok = false, applied = false;
			std::string error;
			std::vector<float> v;   // per block x, y
			float X(int bx, int by) const { return v[(static_cast<size_t>(by) * kBw + bx) * 2]; }
			float Y(int bx, int by) const { return v[(static_cast<size_t>(by) * kBw + bx) * 2 + 1]; }
		};

		// One VectorField::Run on a fresh pass object over the synthetic inputs.
		struct Harness
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_tex field = nullptr, trust = nullptr, labels = nullptr;
			std::vector<pl_rect2df> holds;   // source-pixel rectangles the extras hold still (Geometry::holds)
			bool cropSet = false;            // a test's own destination rectangle (scaled / offset): the source stays the whole picture
			pl_rect2df targetCrop{};

			~Harness()
			{
				// the fixture (declared first) is still alive here
				if (gpu)
				{
					pl_tex_destroy(gpu, &field);
					pl_tex_destroy(gpu, &trust);
					pl_tex_destroy(gpu, &labels);
				}
			}

			void Start()
			{
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
				gpu = fixture.Gpu();
			}

			void SetField(const std::vector<Block>& blocks, float trustedShare)
			{
				pl_tex_destroy(gpu, &field);
				pl_tex_destroy(gpu, &trust);
				std::vector<float> f;
				for (const Block& b : blocks)
				{
					f.push_back(b.trusted ? b.x : 0.0f);
					f.push_back(b.trusted ? b.y : 0.0f);
					f.push_back(b.trusted ? 1.0f : 0.0f);
					f.push_back(0.0f);
				}
				field = MakeRgba32f(gpu, kBw, kBh, f);
				trust = MakeRgba32f(gpu, 1, 1, { trustedShare, 1.0f, 0.0f, 0.0f });
			}

			void SetLabels(const std::vector<Label>& l)
			{
				pl_tex_destroy(gpu, &labels);
				std::vector<float> d;
				for (const Label& x : l)
				{
					d.push_back(x.mx);
					d.push_back(x.my);
					d.push_back(x.residual);
					d.push_back(static_cast<float>(x.code));
				}
				labels = MakeRgba32f(gpu, kBw, kBh, d);
			}

			Out Run(const VpRepair::CameraConsumerInput* input, bool toNext)
			{
				Out out;
				DejudderRendered::VectorField pass(fixture.Log(), gpu, true);
				DejudderRendered::Geometry g;
				g.sourceCrop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
				g.targetCrop = cropSet ? targetCrop : g.sourceCrop;
				for (size_t i = 0; i < holds.size() && i < g.holds.size(); ++i)
					g.holds[i] = holds[i];
				g.numHolds = static_cast<int>((std::min)(holds.size(), g.holds.size()));
				pl_tex vectors = nullptr;
				out.ok = pass.Run(field, trust, kMinShare, kShift, g, kW, kH, vectors, nullptr, nullptr, nullptr, toNext, input);
				out.error = pass.Error();
				out.applied = pass.CameraApplied();
				Assert::IsTrue(out.ok, ExtendedRangeGpuProbe::ToWide("VectorField::Run failed: " + out.error).c_str());
				Assert::IsNotNull(vectors);
				std::vector<uint16_t> half(static_cast<size_t>(vectors->params.w) * vectors->params.h * 4);
				pl_tex_transfer_params d{};
				d.tex = vectors;
				d.ptr = half.data();
				pl_gpu_finish(gpu);
				Assert::IsTrue(pl_tex_download(gpu, &d), L"the vectors are not host-readable");
				for (size_t i = 0; i + 3 < half.size(); i += 4)
				{
					out.v.push_back(HalfToFloat(half[i]));
					out.v.push_back(HalfToFloat(half[i + 1]));
				}
				return out;
			}

			VpRepair::CameraConsumerInput Input(float weight, int prefer = 0, int gridW = kBw, int gridH = kBh) const
			{
				VpRepair::CameraConsumerInput in;
				in.labels = labels;
				in.gridW = gridW;
				in.gridH = gridH;
				in.weight = weight;
				in.prefer = prefer;
				in.absThr = 0.5f;
				in.relThr = 0.0625f;
				return in;
			}
		};

		std::vector<Block> UniformField()
		{
			std::vector<Block> b(static_cast<size_t>(kBw) * kBh);
			for (Block& x : b) { x.x = kVx; x.y = kVy; }
			return b;
		}

		// Labels that mark every trusted block as Camera with a model vector very different from the measured one (a test that must
		// ignore them proves it), and leave the rest unlabelled.
		std::vector<Label> AllCameraLabels(float mx, float my)
		{
			std::vector<Label> l(static_cast<size_t>(kBw) * kBh);
			for (Label& x : l) { x.mx = mx; x.my = my; x.residual = 0.0f; x.code = 1; }
			return l;
		}

		void AssertSame(const Out& a, const Out& b, const wchar_t* what)
		{
			Assert::AreEqual(a.v.size(), b.v.size());
			for (size_t i = 0; i < a.v.size(); ++i)
				Assert::IsTrue(a.v[i] == b.v[i], what);
		}
	}

	TEST_CLASS(VectorFieldCameraGpuTests)
	{
	public:
		// The to-next vector of a trusted block with no camera is the measured one scaled by (1 - shift): its value is the unit
		// everything below is expressed in.
		static float Unit(const Out& base)
		{
			Assert::IsTrue(std::fabs(base.X(0, 0)) > 0.1f, L"the base run must move a trusted block");
			return base.X(0, 0) / kVx;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MeasuredTrustedBlocksWithPreferOffAreIdenticalToNoLabels)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MeasuredTrustedBlocksWithPreferOffAreIdenticalToNoLabels)
		{
			Harness h;
			h.Start();
			h.SetField(UniformField(), 1.0f);
			h.SetLabels(AllCameraLabels(-30.0f, 17.0f));   // Camera labels that would change a block if the camera were allowed to
			const Out base = h.Run(nullptr, true);
			const VpRepair::CameraConsumerInput in = h.Input(1.0f, 0);
			const Out cam = h.Run(&in, true);
			Assert::IsFalse(base.applied, L"no labels: today's call");
			Assert::IsTrue(cam.applied, L"the camera variant ran");
			AssertSame(base, cam, L"a measured trusted block keeps its vector (prefer off)");
			Assert::IsTrue(std::fabs(Unit(base) - 0.5f) < 0.01f, L"the unit is (1 - shift): the base body is today's");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AnUntrustedBlockWithAModelLabelTakesTheModelVector)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnUntrustedBlockWithAModelLabelTakesTheModelVector)
		{
			Harness h;
			h.Start();
			std::vector<Block> blocks = UniformField();
			blocks[1 * kBw + 2].trusted = false;                       // block (2, 1)
			h.SetField(blocks, 1.0f);
			std::vector<Label> labels(static_cast<size_t>(kBw) * kBh);
			labels[1 * kBw + 2] = { -6.0f, 3.0f, 0.0f, 1 };            // Camera label, model (-6, 3)
			h.SetLabels(labels);
			const Out base = h.Run(nullptr, true);
			const VpRepair::CameraConsumerInput in = h.Input(1.0f, 0);
			const Out cam = h.Run(&in, true);
			Assert::IsTrue(cam.applied);
			const float unit = Unit(base);
			Assert::IsTrue(base.X(2, 1) == 0.0f && base.Y(2, 1) == 0.0f, L"today: the untrusted block holds (no vector)");
			Assert::IsTrue(std::fabs(cam.X(2, 1) - unit * -6.0f) < 0.02f && std::fabs(cam.Y(2, 1) - unit * 3.0f) < 0.02f,
				L"camera: the untrusted Camera block takes the model vector");
			for (int by = 0; by < kBh; ++by)
				for (int bx = 0; bx < kBw; ++bx)
					if (bx != 2 || by != 1)
						Assert::IsTrue(cam.X(bx, by) == base.X(bx, by) && cam.Y(bx, by) == base.Y(bx, by), L"every other block is today's");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AModelVectorMapsThroughAScaledOrOffsetTargetCropLikeAMeasuredOne)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AModelVectorMapsThroughAScaledOrOffsetTargetCropLikeAMeasuredOne)
		{
			// The camera model vector is in source pixels, like a measured one: it must go through the same crop mapping. So an
			// untrusted Camera block whose model equals the measured (4, 2) gives exactly what a trusted block measuring (4, 2) gives,
			// whatever the destination rectangle (the whole picture, scaled to half, or offset).
			const pl_rect2df crops[3] = {
				{ 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) },
				{ 0.0f, 0.0f, kW / 2.0f, kH / 2.0f },
				{ 8.0f, 4.0f, 8.0f + kW, 4.0f + kH } };
			for (int c = 0; c < 3; ++c)
			{
				Harness h;
				h.Start();
				h.cropSet = true;
				h.targetCrop = crops[c];
				h.SetField(UniformField(), 1.0f);
				std::vector<Label> labels(static_cast<size_t>(kBw) * kBh);
				for (Label& x : labels) { x.mx = kVx; x.my = kVy; x.residual = 0.0f; x.code = 1; }
				h.SetLabels(labels);
				const Out measured = h.Run(nullptr, true);
				std::vector<Block> allUntrusted = UniformField();
				for (Block& b : allUntrusted) b.trusted = false;
				h.SetField(allUntrusted, 1.0f);
				const VpRepair::CameraConsumerInput in = h.Input(1.0f, 0);
				const Out cam = h.Run(&in, true);
				Assert::IsTrue(cam.applied, L"the camera variant ran under this crop");
				Assert::IsTrue(std::fabs(measured.X(1, 1)) > 0.01f, L"the crop leaves a moving vector to compare");
				for (int by = 0; by < kBh; ++by)
					for (int bx = 0; bx < kBw; ++bx)
						Assert::IsTrue(std::fabs(cam.X(bx, by) - measured.X(bx, by)) < 0.02f &&
							std::fabs(cam.Y(bx, by) - measured.Y(bx, by)) < 0.02f,
							L"the model vector goes through the same crop mapping as a measured one");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ABlendWeightMixesTheMeasuredAndTheModelVector)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ABlendWeightMixesTheMeasuredAndTheModelVector)
		{
			// A trusted block whose model agrees within noise and prefer on: weight 0.5 = halfway between measured and model.
			Harness h;
			h.Start();
			h.SetField(UniformField(), 1.0f);
			std::vector<Label> labels(static_cast<size_t>(kBw) * kBh);
			labels[0] = { 6.0f, 2.0f, 0.0f, 1 };   // block (0, 0): Camera, residual 0 (inside the limit), model (6, 2)
			h.SetLabels(labels);
			const Out base = h.Run(nullptr, true);
			const VpRepair::CameraConsumerInput in = h.Input(0.5f, 1);
			const Out cam = h.Run(&in, true);
			Assert::IsTrue(cam.applied);
			const float unit = Unit(base);
			Assert::IsTrue(std::fabs(cam.X(0, 0) - unit * 5.0f) < 0.02f, L"half way between 4 and 6");
			Assert::IsTrue(std::fabs(cam.Y(0, 0) - unit * 2.0f) < 0.02f);
			Assert::IsTrue(cam.X(1, 0) == base.X(1, 0), L"an unlabelled block is today's");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ACutStillHoldsEveryBlockWhateverTheLabelsSay)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ACutStillHoldsEveryBlockWhateverTheLabelsSay)
		{
			// frame_trust below min_trusted_share: the whole frame holds today; the camera never overrides that.
			Harness h;
			h.Start();
			std::vector<Block> blocks = UniformField();
			blocks[1 * kBw + 2].trusted = false;
			h.SetField(blocks, 0.2f);
			h.SetLabels(AllCameraLabels(-6.0f, 3.0f));
			const VpRepair::CameraConsumerInput in = h.Input(1.0f, 1);
			const Out cam = h.Run(&in, true);
			Assert::IsTrue(cam.applied, L"the camera variant ran (the cut is decided inside it)");
			for (size_t i = 0; i < cam.v.size(); ++i)
				Assert::IsTrue(cam.v[i] == 0.0f, L"a cut holds every block");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AHoldLabelOnAnUntrustedBlockGivesNoVector)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AHoldLabelOnAnUntrustedBlockGivesNoVector)
		{
			Harness h;
			h.Start();
			std::vector<Block> blocks = UniformField();
			blocks[2 * kBw + 3].trusted = false;                       // block (3, 2)
			h.SetField(blocks, 1.0f);
			std::vector<Label> labels(static_cast<size_t>(kBw) * kBh);
			labels[2 * kBw + 3] = { -6.0f, 3.0f, 0.0f, 3 };            // Hold: not a Camera label
			h.SetLabels(labels);
			const Out base = h.Run(nullptr, true);
			const VpRepair::CameraConsumerInput in = h.Input(1.0f, 0);
			const Out cam = h.Run(&in, true);
			Assert::IsTrue(cam.applied);
			Assert::IsTrue(cam.X(3, 2) == 0.0f && cam.Y(3, 2) == 0.0f, L"Hold = no vector, as an untrusted block today");
			AssertSame(base, cam, L"the Hold block is today's hold, every other block unchanged");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ANonToNextCallIgnoresTheLabels)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ANonToNextCallIgnoresTheLabels)
		{
			// The extras' own warp moves the picture by the measured field: the labels count only for B's first present.
			Harness h;
			h.Start();
			std::vector<Block> blocks = UniformField();
			blocks[1 * kBw + 2].trusted = false;
			h.SetField(blocks, 1.0f);
			h.SetLabels(AllCameraLabels(-6.0f, 3.0f));
			const Out base = h.Run(nullptr, false);
			const VpRepair::CameraConsumerInput in = h.Input(1.0f, 1);
			const Out cam = h.Run(&in, false);
			Assert::IsFalse(cam.applied, L"labels given to a not-to-next call are not applied (the caller counts it)");
			AssertSame(base, cam, L"not to next: today's vectors exactly");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AGridMismatchUsesTodaysVectors)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AGridMismatchUsesTodaysVectors)
		{
			Harness h;
			h.Start();
			std::vector<Block> blocks = UniformField();
			blocks[1 * kBw + 2].trusted = false;
			h.SetField(blocks, 1.0f);
			h.SetLabels(AllCameraLabels(-6.0f, 3.0f));
			const Out base = h.Run(nullptr, true);
			const VpRepair::CameraConsumerInput wrongWidth = h.Input(1.0f, 1, kBw + 1, kBh);
			const VpRepair::CameraConsumerInput wrongHeight = h.Input(1.0f, 1, kBw, kBh - 1);
			const Out a = h.Run(&wrongWidth, true);
			const Out b = h.Run(&wrongHeight, true);
			Assert::IsFalse(a.applied);
			Assert::IsFalse(b.applied);
			AssertSame(base, a, L"a grid that is not the field's: today's vectors");
			AssertSame(base, b, L"a grid that is not the field's: today's vectors");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AHeldRectangleStaysHeldUnderTheCamera)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AHeldRectangleStaysHeldUnderTheCamera)
		{
			// The extras' held rectangles (a moved subtitle) keep A's picture: their vectors are zero, whatever the camera labels say.
			Harness h;
			h.Start();
			std::vector<Block> blocks = UniformField();
			blocks[1 * kBw + 2].trusted = false;                       // block (2, 1): untrusted, Camera label inside the hold
			h.SetField(blocks, 1.0f);
			std::vector<Label> labels(static_cast<size_t>(kBw) * kBh);
			labels[1 * kBw + 2] = { -6.0f, 3.0f, 0.0f, 1 };
			labels[1 * kBw + 1] = { 4.0f, 2.0f, 0.0f, 1 };             // block (1, 1): trusted, an agreeing Camera label inside the hold
			h.SetLabels(labels);
			h.holds.push_back(pl_rect2df{ 16.0f, 16.0f, 48.0f, 32.0f });   // blocks (1, 1) and (2, 1)
			const Out base = h.Run(nullptr, true);
			const VpRepair::CameraConsumerInput in = h.Input(1.0f, 1);
			const Out cam = h.Run(&in, true);
			Assert::IsTrue(cam.applied);
			Assert::IsTrue(base.X(1, 1) == 0.0f && base.Y(1, 1) == 0.0f, L"today: the held rectangle holds the trusted block");
			Assert::IsTrue(cam.X(1, 1) == 0.0f && cam.Y(1, 1) == 0.0f, L"camera: the trusted block inside the hold stays held");
			Assert::IsTrue(cam.X(2, 1) == 0.0f && cam.Y(2, 1) == 0.0f, L"camera: the untrusted Camera block inside the hold stays held");
			for (int by = 0; by < kBh; ++by)
				for (int bx = 0; bx < kBw; ++bx)
					if (!(by == 1 && (bx == 1 || bx == 2)))
						Assert::IsTrue(cam.X(bx, by) == base.X(bx, by) && cam.Y(bx, by) == base.Y(bx, by), L"outside the hold: the same as without labels");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NullLabelsAndAZeroWeightAreByteIdenticalToToday)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NullLabelsAndAZeroWeightAreByteIdenticalToToday)
		{
			Harness h;
			h.Start();
			std::vector<Block> blocks = UniformField();
			blocks[1 * kBw + 2].trusted = false;
			h.SetField(blocks, 1.0f);
			h.SetLabels(AllCameraLabels(-6.0f, 3.0f));
			const Out first = h.Run(nullptr, true);
			const Out second = h.Run(nullptr, true);
			Assert::IsFalse(first.applied);
			Assert::IsFalse(second.applied);
			AssertSame(first, second, L"deterministic");
			// A zero weight is step 0 of the accessor: measured stays, untrusted holds.
			const VpRepair::CameraConsumerInput zero = h.Input(0.0f, 1);
			const Out w0 = h.Run(&zero, true);
			Assert::IsTrue(w0.applied);
			AssertSame(first, w0, L"weight 0 = today's vectors");
		}
	};
}
