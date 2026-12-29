// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Independent Adversarial Red-Team Tests for Scene Camera Step 1 (pure CPU unit tests).
// Verifies:
//   1. Embedded CardCameraShaderSource.h matches on-disk scene_camera/card.hlsl byte-for-byte
//      (exact 27,136 bytes, zero CRLF mangling, all 33 compute shader entry points present),
//      with in-test negative controls proving single-bit divergence and unknown entry names fail.
//   2. CardCameraCB struct layout (48 bytes, exact member offsets/sizes, default values) and
//      contract geometry constants match card.hlsl cbuffer C0 and #defines.
//   3. EvaluateCameraMotion (identity, translation, projective h6/h7 distortion, 4K scaling
//      equivalence from CAMERA-BUILD-SPEC-2 Section 6, inverse round-trip, singular w == 0 and
//      null/non-finite rejection) plus MakeCameraRecordFromState (valid/invalid gating, exact
//      h[9] and hInv[9] bit-copy, unmutated input) with in-test negative controls.
//   4. CardCameraRunner::Init(nullptr, nullptr) and all pre-Init operations reject cleanly
//      with non-empty LastError(), zero AllocatedVramBytes(), and no crash.
//
// Pure CPU only: zero D3D11/DXGI calls, zero hardware dependencies.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <VP-V/modules/motion/estimation/scene_camera/CardCameraRunner.h>
#include <VP-V/modules/motion/estimation/scene_camera/CardCameraShaderSource.h>

#include "CppUnitTest.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		namespace fs = std::filesystem;

		std::wstring Step1CpuToWide(const std::string& text)
		{
			return std::wstring(text.begin(), text.end());
		}

		bool Step1TryFindCardHlslFrom(const fs::path& startDir, fs::path& outPath)
		{
			std::error_code ec;
			fs::path cur = fs::weakly_canonical(startDir, ec);
			if (ec || cur.empty())
				cur = startDir;

			for (int depth = 0; depth < 12 && !cur.empty(); ++depth)
			{
				const fs::path direct = cur / "card.hlsl";
				const fs::path siblingHeader = cur / "CardCameraRunner.h";
				if (fs::is_regular_file(direct, ec) && !ec && fs::is_regular_file(siblingHeader, ec) && !ec)
				{
					outPath = direct;
					return true;
				}

				const fs::path rel = cur / "src" / "VP-V" / "modules" / "motion" / "estimation" / "scene_camera" / "card.hlsl";
				if (fs::is_regular_file(rel, ec) && !ec)
				{
					outPath = rel;
					return true;
				}

				const fs::path parent = cur.parent_path();
				if (parent == cur)
					break;
				cur = parent;
			}
			return false;
		}

		fs::path Step1LocateCardHlslOrFail()
		{
			fs::path found;
			const fs::path thisFile(__FILE__);
			if (Step1TryFindCardHlslFrom(thisFile.parent_path(), found))
				return found;

			std::error_code ec;
			const fs::path cwd = fs::current_path(ec);
			if (!ec && Step1TryFindCardHlslFrom(cwd, found))
				return found;

			std::string msg = "Failed to locate src/VP-V/modules/motion/estimation/scene_camera/card.hlsl searching upward from __FILE__ (";
			msg += __FILE__;
			msg += ") and cwd (";
			msg += cwd.string();
			msg += ")";
			Logger::WriteMessage((msg + "\n").c_str());
			Assert::Fail(Step1CpuToWide(msg).c_str());
			return {};
		}

		std::vector<uint8_t> Step1ReadFileBytesOrFail(const fs::path& filePath)
		{
			std::ifstream in(filePath, std::ios::binary | std::ios::ate);
			if (!in.is_open())
			{
				const std::string msg = "Failed to open file: " + filePath.string();
				Logger::WriteMessage((msg + "\n").c_str());
				Assert::Fail(Step1CpuToWide(msg).c_str());
			}
			const std::streamoff size = in.tellg();
			Assert::IsTrue(size >= 0, L"tellg returned negative size");
			in.seekg(0, std::ios::beg);
			std::vector<uint8_t> bytes(static_cast<std::size_t>(size));
			if (size > 0)
			{
				in.read(reinterpret_cast<char*>(bytes.data()), size);
				Assert::IsTrue(in.good(), L"Short read while reading card.hlsl");
			}
			return bytes;
		}
	} // namespace

	TEST_CLASS(CardCameraStep1CpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(EmbeddedCardHlslMatchesVerbatimFileByteForByte)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EmbeddedCardHlslMatchesVerbatimFileByteForByte)
		{
			const fs::path hlslPath = Step1LocateCardHlslOrFail();
			const std::vector<uint8_t> diskBytes = Step1ReadFileBytesOrFail(hlslPath);

			constexpr std::size_t kExpectedBytes = 27136u;
			Assert::AreEqual<std::size_t>(kExpectedBytes, diskBytes.size(),
				L"On-disk card.hlsl must be exactly 27,136 bytes (verbatim CAMERA-TEST-11 copy)");
			Assert::AreEqual<std::size_t>(kExpectedBytes, VpSceneCamera::kCardCameraHlslByteCount,
				L"kCardCameraHlslByteCount must be 27,136");
			Assert::AreEqual<std::size_t>(kExpectedBytes, VpSceneCamera::CardCameraHlslSize(),
				L"CardCameraHlslSize() must return 27,136");
			Assert::IsNotNull(VpSceneCamera::CardCameraHlslData(), L"CardCameraHlslData() must be non-null");

			const std::string_view embeddedView = VpSceneCamera::CardCameraHlslSource();
			Assert::AreEqual<std::size_t>(kExpectedBytes, embeddedView.size(),
				L"CardCameraHlslSource().size() must match 27,136 bytes");
			Assert::IsTrue(embeddedView.data() == VpSceneCamera::CardCameraHlslData(),
				L"CardCameraHlslSource().data() must point to CardCameraHlslData()");

			if (std::memcmp(diskBytes.data(), VpSceneCamera::CardCameraHlslData(), kExpectedBytes) != 0)
			{
				std::size_t firstDiff = 0;
				for (; firstDiff < kExpectedBytes; ++firstDiff)
				{
					const uint8_t embByte = static_cast<uint8_t>(VpSceneCamera::CardCameraHlslData()[firstDiff]);
					if (diskBytes[firstDiff] != embByte)
						break;
				}
				char msg[256] = {};
				std::snprintf(msg, sizeof(msg),
					"Embedded card.hlsl diverges from %s at byte %zu: disk=0x%02X embedded=0x%02X",
					hlslPath.string().c_str(),
					firstDiff,
					static_cast<unsigned>(diskBytes[firstDiff]),
					static_cast<unsigned>(static_cast<uint8_t>(VpSceneCamera::CardCameraHlslData()[firstDiff])));
				Logger::WriteMessage((std::string(msg) + "\n").c_str());
				Assert::Fail(Step1CpuToWide(msg).c_str());
			}

			// Verify LF line endings (no CRLF corruption on disk or embedded buffer).
			Assert::IsTrue(embeddedView.find('\r') == std::string_view::npos,
				L"Verbatim card.hlsl must use LF line endings without CR bytes");

			// Verify all 33 compute shader entry points from card.hlsl / card.cpp exist in the embedded source.
			static constexpr const char* kRequiredEntries[VpSceneCamera::kShaderCount] = {
				"Means", "Local", "Hold", "Carry", "Clear", "Neigh", "Dense",
				"Rows", "List", "Tries", "Best", "FitSum", "FitSolve", "Use",
				"ShSum", "Red", "ShSolve", "Struct", "Costs", "Meas", "Past",
				"Lev0", "Lev", "Ring", "Glob", "GlobEnd", "Prior", "Final",
				"Through", "EndPair", "BlurX", "BlurY", "Slope"
			};
			Assert::AreEqual<int>(33, VpSceneCamera::kShaderCount, L"Expected exactly 33 compute shaders");
			for (int i = 0; i < VpSceneCamera::kShaderCount; ++i)
			{
				const std::string declNeedle = std::string("void ") + kRequiredEntries[i] + "(";
				if (embeddedView.find(declNeedle) == std::string_view::npos)
				{
					const std::string msg = "Missing required compute shader entry point in embedded card.hlsl: " + declNeedle;
					Logger::WriteMessage((msg + "\n").c_str());
					Assert::Fail(Step1CpuToWide(msg).c_str());
				}
			}

			// In-test negative controls (Rule 3): single-bit flip is detected; nonexistent entry point is absent.
			std::vector<uint8_t> mutated = diskBytes;
			mutated[kExpectedBytes / 2u] ^= 0x01u;
			Assert::IsTrue(std::memcmp(mutated.data(), VpSceneCamera::CardCameraHlslData(), kExpectedBytes) != 0,
				L"Negative control: single-bit mutation must fail byte-for-byte comparison");
			Assert::IsTrue(embeddedView.find("void NonExistentCameraEntry(") == std::string_view::npos,
				L"Negative control: bogus entry point must not match");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CardCameraCBLayoutMatchesShaderContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CardCameraCBLayoutMatchesShaderContract)
		{
			using VpSceneCamera::CardCameraCB;

			Assert::AreEqual<std::size_t>(48u, sizeof(CardCameraCB),
				L"CardCameraCB must be exactly 48 bytes (3 x 16-byte HLSL cbuffer rows)");
			Assert::AreEqual<std::size_t>(0u, sizeof(CardCameraCB) % 16u,
				L"D3D11 constant buffer size must be a 16-byte multiple");

			// Exact member offsets and sizes matching card.hlsl cbuffer C0 (line 8):
			// cbuffer C0 : register(b0) { float W, H; int slot, lag; int P0i, P1i, P2i, P3i; float useP, chain, hasPrev, dummy; };
			Assert::AreEqual<std::size_t>(0u, offsetof(CardCameraCB, W), L"W offset");
			Assert::AreEqual<std::size_t>(4u, offsetof(CardCameraCB, H), L"H offset");
			Assert::AreEqual<std::size_t>(8u, offsetof(CardCameraCB, slot), L"slot offset");
			Assert::AreEqual<std::size_t>(12u, offsetof(CardCameraCB, lag), L"lag offset");
			Assert::AreEqual<std::size_t>(16u, offsetof(CardCameraCB, P0), L"P0 offset");
			Assert::AreEqual<std::size_t>(20u, offsetof(CardCameraCB, P1), L"P1 offset");
			Assert::AreEqual<std::size_t>(24u, offsetof(CardCameraCB, P2), L"P2 offset");
			Assert::AreEqual<std::size_t>(28u, offsetof(CardCameraCB, P3), L"P3 offset");
			Assert::AreEqual<std::size_t>(32u, offsetof(CardCameraCB, useP), L"useP offset");
			Assert::AreEqual<std::size_t>(36u, offsetof(CardCameraCB, chain), L"chain offset");
			Assert::AreEqual<std::size_t>(40u, offsetof(CardCameraCB, hasPrev), L"hasPrev offset");
			Assert::AreEqual<std::size_t>(44u, offsetof(CardCameraCB, dummy), L"dummy offset");

			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::W));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::H));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::slot));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::lag));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::P0));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::P1));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::P2));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::P3));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::useP));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::chain));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::hasPrev));
			Assert::AreEqual<std::size_t>(4u, sizeof(CardCameraCB::dummy));

			// Verify default values match card.cpp initial CB state.
			const CardCameraCB cb{};
			Assert::AreEqual(1920.0f, cb.W);
			Assert::AreEqual(1080.0f, cb.H);
			Assert::AreEqual<int32_t>(0, cb.slot);
			Assert::AreEqual<int32_t>(0, cb.lag);
			Assert::AreEqual<int32_t>(0, cb.P0);
			Assert::AreEqual<int32_t>(0, cb.P1);
			Assert::AreEqual<int32_t>(0, cb.P2);
			Assert::AreEqual<int32_t>(0, cb.P3);
			Assert::AreEqual(1.0f, cb.useP);
			Assert::AreEqual(0.0f, cb.chain);
			Assert::AreEqual(0.0f, cb.hasPrev);
			Assert::AreEqual(0.0f, cb.dummy);

			// Cross-check the embedded shader's cbuffer C0 declaration matches the exact 12-member signature.
			const std::string_view src = VpSceneCamera::CardCameraHlslSource();
			Assert::IsTrue(
				src.find("cbuffer C0 : register(b0) { float W, H; int slot, lag; int P0i, P1i, P2i, P3i; float useP, chain, hasPrev, dummy; };")
				!= std::string_view::npos,
				L"Embedded card.hlsl cbuffer C0 declaration must match CardCameraCB field order");

			// Verify geometry / table / mark contract constants match card.hlsl and Spec Section 6.
			Assert::AreEqual<int>(1920, VpSceneCamera::kRefWidth);
			Assert::AreEqual<int>(1080, VpSceneCamera::kRefHeight);
			Assert::AreEqual<int>(960, VpSceneCamera::kHalfWidth);
			Assert::AreEqual<int>(540, VpSceneCamera::kHalfHeight);
			Assert::AreEqual<int>(16, VpSceneCamera::kBlockSizePx);
			Assert::AreEqual<int>(120, VpSceneCamera::kBlockCols);
			Assert::AreEqual<int>(67, VpSceneCamera::kBlockRows);
			Assert::AreEqual<int>(8040, VpSceneCamera::kBlockCount);
			Assert::AreEqual<int>(240, VpSceneCamera::kNvofCols);
			Assert::AreEqual<int>(135, VpSceneCamera::kNvofRows);
			Assert::AreEqual<int>(32400, VpSceneCamera::kNvofCellCount);
			Assert::AreEqual<int>(5, VpSceneCamera::kRingSlots);
			Assert::AreEqual<int>(128, VpSceneCamera::kCameraStateFloats);
			Assert::AreEqual<uint8_t>(1u, static_cast<uint8_t>(VpSceneCamera::kMarkKnown));
			Assert::AreEqual<uint8_t>(2u, static_cast<uint8_t>(VpSceneCamera::kMarkPlaneBetter));
			Assert::AreEqual<uint8_t>(4u, static_cast<uint8_t>(VpSceneCamera::kMarkTrustHint));
			Assert::AreEqual<uint8_t>(8u, static_cast<uint8_t>(VpSceneCamera::kMarkMovesWithCamera));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EvaluateCameraMotionAndRecordHelpers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EvaluateCameraMotionAndRecordHelpers)
		{
			// 1. Identity homography -> exact zero displacement everywhere.
			const float hIdentity[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
			const float sampleCoords[][2] = { { 0.0f, 0.0f }, { 480.0f, -270.0f }, { -960.0f, 540.0f } };
			for (const auto& pt : sampleCoords)
			{
				float dx = 99.0f;
				float dy = -99.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(hIdentity, pt[0], pt[1], dx, dy),
					L"Identity evaluation must succeed");
				Assert::AreEqual(0.0f, dx, L"Identity dx must be 0");
				Assert::AreEqual(0.0f, dy, L"Identity dy must be 0");
			}

			// 2. Pure translation (exact binary fractions -> exact IEEE-754 float equality) + negative control.
			const float hTranslate[9] = { 1.0f, 0.0f, -3.25f, 0.0f, 1.0f, 1.75f, 0.0f, 0.0f, 1.0f };
			{
				float dx = 0.0f;
				float dy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(hTranslate, 312.5f, -144.25f, dx, dy),
					L"Translation evaluation must succeed");
				Assert::AreEqual(-3.25f, dx, L"Translation dx mismatch");
				Assert::AreEqual(1.75f, dy, L"Translation dy mismatch");
				// In-test negative control (Rule 3): non-identity matrix produces non-zero motion.
				Assert::IsTrue(std::hypot(dx, dy) > 3.0f,
					L"Negative control: non-identity translation must produce non-zero displacement");
			}

			// 3. Full projective homography with non-zero h6/h7 distortion vs double-precision formula.
			const float hProj[9] = {
				1.002f, -0.0015f, -1.5f,
				0.0012f, 0.9985f, 2.25f,
				4.0e-6f, -3.0e-6f, 1.0f
			};
			{
				const float x = 640.0f;
				const float y = -360.0f;
				float dx = 0.0f;
				float dy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(hProj, x, y, dx, dy),
					L"Projective evaluation must succeed");

				const double wd = static_cast<double>(hProj[6]) * x + static_cast<double>(hProj[7]) * y + static_cast<double>(hProj[8]);
				const double refDx = (static_cast<double>(hProj[0]) * x + static_cast<double>(hProj[1]) * y + static_cast<double>(hProj[2])) / wd - x;
				const double refDy = (static_cast<double>(hProj[3]) * x + static_cast<double>(hProj[4]) * y + static_cast<double>(hProj[5])) / wd - y;
				// Derived float32 rounding bound at |x|,|y| <= 1000: ~1000 * FLT_EPSILON (~1.2e-4 px).
				constexpr double kFloat32Tol = 2.0e-4;
				Assert::IsTrue(std::fabs(static_cast<double>(dx) - refDx) <= kFloat32Tol,
					L"Projective dx must match exact formula");
				Assert::IsTrue(std::fabs(static_cast<double>(dy) - refDy) <= kFloat32Tol,
					L"Projective dy must match exact formula");

				// In-test negative control: ignoring h6/h7 (w = 1) produces a large error (> 1 px at this corner).
				const double affineDx = (static_cast<double>(hProj[0]) * x + static_cast<double>(hProj[1]) * y + static_cast<double>(hProj[2])) - x;
				Assert::IsTrue(std::fabs(static_cast<double>(dx) - affineDx) > 1.0,
					L"Negative control: projective h6/h7 terms must materially affect displacement");

				// 4. 4K coordinate scaling contract from Spec Section 6 line 78:
				//    "For a 4K source: h2, h5 x 2; h6, h7 / 2."
				const float hProj4k[9] = {
					hProj[0], hProj[1], hProj[2] * 2.0f,
					hProj[3], hProj[4], hProj[5] * 2.0f,
					hProj[6] * 0.5f, hProj[7] * 0.5f, hProj[8]
				};
				float dx4k = 0.0f;
				float dy4k = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(hProj4k, x * 2.0f, y * 2.0f, dx4k, dy4k),
					L"4K scaled evaluation must succeed");
				Assert::IsTrue(std::fabs(static_cast<double>(dx4k) - 2.0 * static_cast<double>(dx)) <= 5.0e-4,
					L"4K scaled dx must equal 2 * 1080p dx");
				Assert::IsTrue(std::fabs(static_cast<double>(dy4k) - 2.0 * static_cast<double>(dy)) <= 5.0e-4,
					L"4K scaled dy must equal 2 * 1080p dy");

				// In-test negative control: unscaled h6/h7 on 4K coordinates violates 2x scaling (> 2 px off).
				const float hWrong4k[9] = {
					hProj[0], hProj[1], hProj[2] * 2.0f,
					hProj[3], hProj[4], hProj[5] * 2.0f,
					hProj[6], hProj[7], hProj[8]
				};
				float wrongDx4k = 0.0f;
				float wrongDy4k = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(hWrong4k, x * 2.0f, y * 2.0f, wrongDx4k, wrongDy4k));
				Assert::IsTrue(std::fabs(static_cast<double>(wrongDx4k) - 2.0 * static_cast<double>(dx)) > 2.0,
					L"Negative control: omitting h6/h7 / 2 scaling on 4K must diverge measurably");

				// 5. Inverse projective round-trip (Spec Section 6: backward = same formula with inverse).
				const double a = hProj[0], b = hProj[1], c = hProj[2];
				const double d = hProj[3], e = hProj[4], f = hProj[5];
				const double g = hProj[6], h = hProj[7], k = hProj[8];
				const double m[9] = {
					e * k - f * h, c * h - b * k, b * f - c * e,
					f * g - d * k, a * k - c * g, c * d - a * f,
					d * h - e * g, b * g - a * h, a * e - b * d
				};
				float hInv[9] = {};
				for (int i = 0; i < 9; ++i)
					hInv[i] = static_cast<float>(m[i] / m[8]);

				float bdx = 0.0f;
				float bdy = 0.0f;
				Assert::IsTrue(VpSceneCamera::EvaluateCameraMotion(hInv, x + dx, y + dy, bdx, bdy),
					L"Inverse projective evaluation must succeed");
				Assert::IsTrue(std::hypot((x + dx + bdx) - x, (y + dy + bdy) - y) <= 1.0e-3f,
					L"Forward + inverse projective motion must round-trip back to origin point");
			}

			// 6. Singular w == 0, null pointer, and non-finite inputs must return false and zero outputs.
			{
				const float hZeroW[9] = { 1.0f, 0.0f, 2.0f, 0.0f, 1.0f, -3.0f, 0.0f, 0.0f, 0.0f };
				float dx = 12.0f;
				float dy = -34.0f;
				Assert::IsFalse(VpSceneCamera::EvaluateCameraMotion(hZeroW, 10.0f, 20.0f, dx, dy),
					L"Zero-w matrix must return false");
				Assert::AreEqual(0.0f, dx, L"Failed call must zero outDx");
				Assert::AreEqual(0.0f, dy, L"Failed call must zero outDy");

				const float hHorizon[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.01f, 0.0f, -1.0f };
				dx = 5.0f;
				dy = 6.0f;
				Assert::IsFalse(VpSceneCamera::EvaluateCameraMotion(hHorizon, 100.0f, 0.0f, dx, dy),
					L"Projective horizon point where h6*x + h7*y + h8 == 0 must return false");
				Assert::AreEqual(0.0f, dx);
				Assert::AreEqual(0.0f, dy);

				dx = 7.0f;
				dy = 8.0f;
				Assert::IsFalse(VpSceneCamera::EvaluateCameraMotion(nullptr, 0.0f, 0.0f, dx, dy),
					L"Null homography pointer must return false");
				Assert::AreEqual(0.0f, dx);
				Assert::AreEqual(0.0f, dy);

				float hNan[9] = { 1.0f, 0.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
				dx = 9.0f;
				dy = 10.0f;
				Assert::IsFalse(VpSceneCamera::EvaluateCameraMotion(hNan, 1.0f, 2.0f, dx, dy),
					L"NaN homography entry must return false");
				Assert::AreEqual(0.0f, dx);
				Assert::AreEqual(0.0f, dy);
			}

			// 7. MakeCameraRecordFromState: invalid (hs[49] == 0, hs[127] == 0) vs valid (hs[49] == 1, hs[127] == 1).
			{
				std::array<float, VpSceneCamera::kCameraStateFloats> hs{};
				const float testH[9] = { 1.00015f, -3.5e-5f, -1.45f, 8.9e-6f, 1.00019f, -0.998f, 3.06e-7f, 4.02e-7f, 1.0f };
				const float testHInv[9] = { 0.99985f, 3.5e-5f, 1.45f, -8.9e-6f, 0.99981f, 0.998f, -3.06e-7f, -4.02e-7f, 1.0f };
				for (int i = 0; i < 9; ++i)
				{
					hs[static_cast<std::size_t>(i)] = testH[i];
					hs[static_cast<std::size_t>(50 + i)] = testHInv[i];
				}
				hs[49] = 0.0f;
				hs[64] = 0.375f;
				hs[65] = 0.625f;
				hs[126] = 2468.0f;
				hs[127] = 0.0f;

				const std::array<float, VpSceneCamera::kCameraStateFloats> hsBeforeInvalid = hs;
				const VpSceneCamera::SceneCameraRecord invalidRec = VpSceneCamera::MakeCameraRecordFromState(hs);
				Assert::IsFalse(invalidRec.valid, L"hs[49]==0 / hs[127]==0 must yield valid == false");
				Assert::IsTrue(std::memcmp(invalidRec.h, hIdentity, sizeof(hIdentity)) == 0,
					L"Invalid camera record must keep identity h");
				Assert::IsTrue(std::memcmp(invalidRec.hInv, hIdentity, sizeof(hIdentity)) == 0,
					L"Invalid camera record must keep identity hInv");
				Assert::AreEqual<int32_t>(0, invalidRec.solidBlocks);
				Assert::AreEqual(0.0f, invalidRec.planeShare);
				Assert::AreEqual(0.0f, invalidRec.pictureSpread);
				Assert::AreEqual(0.0f, invalidRec.shiftPx);
				Assert::IsTrue(hs == hsBeforeInvalid, L"MakeCameraRecordFromState must not mutate input hs");

				// Simulates ReadbackCameraState !lastOk override: stale hs[49]==1 while hs[127]==0 stays invalid.
				hs[49] = 1.0f;
				hs[127] = 0.0f;
				const VpSceneCamera::SceneCameraRecord staleRec = VpSceneCamera::MakeCameraRecordFromState(hs);
				Assert::IsFalse(staleRec.valid, L"ReadbackCameraState !lastOk slot (hs[127]==0) must keep valid == false");

				// Valid readback state: both hs[49]==1 and hs[127]==1.
				hs[49] = 1.0f;
				hs[127] = 1.0f;
				const std::array<float, VpSceneCamera::kCameraStateFloats> hsBeforeValid = hs;
				const VpSceneCamera::SceneCameraRecord validRec = VpSceneCamera::MakeCameraRecordFromState(hs);
				Assert::IsTrue(validRec.valid, L"Valid readback state (hs[49]==1, hs[127]==1) must yield valid == true");
				Assert::IsTrue(std::memcmp(validRec.h, testH, sizeof(testH)) == 0,
					L"Valid camera record must copy h[0..8] bit-for-bit from hs[0..8]");
				Assert::IsTrue(std::memcmp(validRec.hInv, testHInv, sizeof(testHInv)) == 0,
					L"Valid camera record must copy hInv[0..8] bit-for-bit from hs[50..58]");
				Assert::AreEqual<int32_t>(2468, validRec.solidBlocks);
				Assert::AreEqual(0.375f, validRec.pictureSpread);
				Assert::AreEqual(0.625f, validRec.planeShare);
				Assert::AreEqual(std::hypot(testH[2], testH[5]), validRec.shiftPx, 1e-6f);
				Assert::IsTrue(hs == hsBeforeValid, L"MakeCameraRecordFromState must not mutate input hs");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InitRejectsNullDeviceAndContextCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InitRejectsNullDeviceAndContextCleanly)
		{
			VpSceneCamera::CardCameraRunner runner;
			Assert::IsFalse(runner.IsInitialized(), L"Default runner must not be initialized");
			Assert::AreEqual<uint64_t>(0u, runner.AllocatedVramBytes(), L"Default runner must allocate 0 VRAM");
			Assert::IsFalse(runner.HasPreviousPair(), L"Default runner must have no previous pair");

			Assert::IsFalse(runner.Init(nullptr, nullptr), L"Init(nullptr, nullptr) must return false");
			Assert::IsFalse(runner.IsInitialized(), L"Runner must remain uninitialized after failed Init");
			Assert::AreEqual<uint64_t>(0u, runner.AllocatedVramBytes(), L"Failed Init must allocate 0 VRAM");
			Assert::IsFalse(runner.LastError().empty(), L"Failed Init must populate LastError()");

			// Verify pre-Init operations fail cleanly with non-empty LastError() and zero crash.
			Assert::IsFalse(runner.ResetState(), L"ResetState before Init must return false");
			Assert::IsFalse(runner.LastError().empty());

			const std::array<uint8_t, 4> dummyLuma{};
			Assert::IsFalse(runner.UploadHalfPictureAndPreprocess(0, dummyLuma.data()),
				L"UploadHalfPictureAndPreprocess before Init must return false");
			Assert::IsFalse(runner.LastError().empty());

			const std::array<float, 4> dummyFloats{};
			VpSceneCamera::FitResult fit{};
			Assert::IsFalse(runner.RunFit(0, dummyFloats.data(), 3, false, false, true, fit),
				L"RunFit before Init must return false");
			Assert::IsFalse(runner.LastError().empty());

			Assert::IsFalse(runner.RunCorrection(0, dummyFloats.data(), false, VpSceneCamera::CorrectionMode::CameraRule),
				L"RunCorrection before Init must return false");
			Assert::IsFalse(runner.LastError().empty());

			Assert::IsFalse(runner.RunPair(0, dummyFloats.data(), dummyFloats.data(), 3, false, true, VpSceneCamera::CorrectionMode::CameraRule),
				L"RunPair before Init must return false");
			Assert::IsFalse(runner.LastError().empty());

			std::array<float, VpSceneCamera::kCameraStateFloats> hs{};
			Assert::IsFalse(runner.ReadbackCameraState(hs), L"ReadbackCameraState before Init must return false");
			Assert::IsFalse(runner.LastError().empty());

			std::vector<float> outField;
			Assert::IsFalse(runner.ReadbackOutputField(outField), L"ReadbackOutputField before Init must return false");
			Assert::IsFalse(runner.LastError().empty());

			// Shutdown on uninitialized runner must be a safe no-op.
			runner.Shutdown();
			Assert::IsFalse(runner.IsInitialized());
			Assert::AreEqual<uint64_t>(0u, runner.AllocatedVramBytes());
		}
	};
} // namespace VideoProcessorTest
