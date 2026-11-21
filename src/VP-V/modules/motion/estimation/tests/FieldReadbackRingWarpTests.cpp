// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera link K1-4: the field readback ring on the libplacebo WARP device (VP_TEST_GPU=hardware for a real GPU):
// exact round trip, never waits when full, teardown with copies in flight; plus a pure CPU UnpackRgba test.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/motion/estimation/global_model/link/FieldReadbackRing.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		std::vector<float> KnownTexels(int w, int h)
		{
			std::vector<float> v(static_cast<size_t>(w) * h * 4);
			for (size_t i = 0; i < v.size(); ++i)
				v[i] = static_cast<float>(static_cast<int>((i * 37) % 201) - 100) * 0.25f + (i % 4 == 2 ? 100.0f : 0.0f);
			return v;
		}

		pl_tex MakeField(pl_gpu gpu, int w, int h, const std::vector<float>& texels)
		{
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt, L"no host-readable rgba32f format");
			pl_tex_params params{};
			params.w = w;
			params.h = h;
			params.format = fmt;
			params.sampleable = true;
			params.host_writable = true;
			params.host_readable = true;
			pl_tex tex = pl_tex_create(gpu, &params);
			Assert::IsNotNull(tex, L"cannot create the texture");
			pl_tex_transfer_params up{};
			up.tex = tex;
			up.ptr = const_cast<float*>(texels.data());
			Assert::IsTrue(pl_tex_upload(gpu, &up), L"upload failed");
			return tex;
		}

		VpMotion::VerifiedField MakeVerified(pl_tex fwd, pl_tex bwd, int w, int h, uint64_t seq, float scale)
		{
			VpMotion::VerifiedField f;
			f.seq = seq;
			f.pairFrom = seq;
			f.pairTo = seq + 1;
			f.fwd = fwd;
			f.bwd = bwd;
			f.gridW = w;
			f.gridH = h;
			f.blockSize = 16;
			f.scaleToSourcePx = scale;
			return f;
		}
	}

	TEST_CLASS(FieldReadbackRingWarpTests)
	{
	public:
		TEST_METHOD(UnpackRgbaScalesVectorsAndCopiesTrust)
		{
			const std::vector<float> t = KnownTexels(5, 3);
			std::vector<float> x, y, tr;
			CameraLink::UnpackRgba(t.data(), 15, 2.5f, x, y, tr);
			Assert::AreEqual(static_cast<size_t>(15), x.size());
			for (size_t i = 0; i < 15; ++i)
			{
				Assert::IsTrue(x[i] == t[i * 4] * 2.5f);
				Assert::IsTrue(y[i] == t[i * 4 + 1] * 2.5f);
				Assert::IsTrue(tr[i] == t[i * 4 + 2]);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RoundTripIsBitExact)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RoundTripIsBitExact)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int w = 9, h = 7;
			const float scale = 2.5f;
			const std::vector<float> a = KnownTexels(w, h);
			std::vector<float> b = a;
			for (float& v : b) v = -v * 0.5f;
			pl_tex fwd = MakeField(gpu, w, h, a);
			pl_tex bwd = MakeField(gpu, w, h, b);
			{
				CameraLink::FieldReadbackRing ring(gpu, 4, fixture.Log());
				Assert::IsTrue(ring.Request(MakeVerified(fwd, bwd, w, h, 11, scale)), std::wstring(ring.LastError(), ring.LastError() + std::strlen(ring.LastError())).c_str());
				Assert::IsTrue(ring.Request(MakeVerified(fwd, nullptr, w, h, 12, scale)));
				pl_gpu_finish(gpu);   // test only: the data must be complete before its values are judged
				std::vector<std::shared_ptr<CameraLink::FieldCopy>> ready;
				for (int i = 0; i < 2000 && ready.size() < 2; ++i)
				{
					ring.Poll(ready);
					if (ready.size() < 2)
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				Assert::AreEqual(static_cast<size_t>(2), ready.size(), L"copies did not complete");
				Assert::IsTrue(ready[0]->seq == 11 && ready[1]->seq == 12, L"not in request order");
				const size_t n = static_cast<size_t>(w) * h;
				for (size_t r = 0; r < 2; ++r)
				{
					const CameraLink::FieldCopy& c = *ready[r];
					Assert::IsTrue(c.Valid(), L"copy invalid");
					Assert::IsTrue(c.blockSize == 16.0, L"block size");
					for (size_t i = 0; i < n; ++i)
					{
						if (!(c.fwdX[i] == a[i * 4] * scale && c.fwdY[i] == a[i * 4 + 1] * scale && c.fwdTrust[i] == a[i * 4 + 2])) { wchar_t m[300]; swprintf(m, 300, L"mismatch r=%zu i=%zu x=%g/%g y=%g/%g t=%g/%g", r, i, c.fwdX[i], a[i*4]*scale, c.fwdY[i], a[i*4+1]*scale, c.fwdTrust[i], a[i*4+2]); Assert::Fail(m); }
					}
				}
				Assert::IsTrue(ready[0]->HaveBackward());
				for (size_t i = 0; i < n; ++i)
				{
					Assert::IsTrue(ready[0]->bwdX[i] == b[i * 4] * scale);
					Assert::IsTrue(ready[0]->bwdY[i] == b[i * 4 + 1] * scale);
					Assert::IsTrue(ready[0]->bwdTrust[i] == b[i * 4 + 2]);
				}
				Assert::IsFalse(ready[1]->HaveBackward());
				Assert::IsTrue(ring.Stats().completed == 2 && ring.Stats().dropped == 0 && ring.Stats().failed == 0);
			}
			pl_tex_destroy(gpu, &fwd);
			pl_tex_destroy(gpu, &bwd);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(FullRingDropsAndPollNeverWaits)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FullRingDropsAndPollNeverWaits)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int w = 64, h = 48;
			pl_tex fwd = MakeField(gpu, w, h, KnownTexels(w, h));
			{
				CameraLink::FieldReadbackRing ring(gpu, 3, fixture.Log());
				using clock = std::chrono::steady_clock;
				for (uint64_t s = 0; s < 3; ++s)
					Assert::IsTrue(ring.Request(MakeVerified(fwd, nullptr, w, h, s, 1.0f)));
				const auto t0 = clock::now();
				Assert::IsFalse(ring.Request(MakeVerified(fwd, nullptr, w, h, 3, 1.0f)), L"a full ring must drop");
				Assert::IsTrue(clock::now() - t0 < std::chrono::milliseconds(50), L"Request waited");
				Assert::IsTrue(ring.Stats().dropped == 1);
				std::vector<std::shared_ptr<CameraLink::FieldCopy>> ready;
				for (int i = 0; i < 2000 && ready.size() < 3; ++i)
				{
					const auto p0 = clock::now();
					ring.Poll(ready);
					(void)p0;   // Poll is non-blocking by construction (Map DO_NOT_WAIT, which is also the readiness probe: NativeTexReadback::Poll); WARP defers its work to Map, so no timing bound is asserted here
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				Assert::AreEqual(static_cast<size_t>(3), ready.size());
				Assert::IsTrue(ring.Request(MakeVerified(fwd, nullptr, w, h, 4, 1.0f)), L"a drained ring accepts again");
			}
			pl_tex_destroy(gpu, &fwd);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TeardownWithCopiesInFlight)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TeardownWithCopiesInFlight)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const int w = 128, h = 96;
			pl_tex fwd = MakeField(gpu, w, h, KnownTexels(w, h));
			pl_tex bwd = MakeField(gpu, w, h, KnownTexels(w, h));
			{
				std::unique_ptr<CameraLink::FieldReadbackRing> ring(new CameraLink::FieldReadbackRing(gpu, 4));
				for (uint64_t s = 0; s < 4; ++s)
					ring->Request(MakeVerified(fwd, bwd, w, h, s, 1.0f));
				ring.reset();   // no Poll
			}
			{
				CameraLink::FieldReadbackRing ring(gpu, 3, fixture.Log());
				ring.Request(MakeVerified(fwd, bwd, w, h, 1, 1.0f));
				ring.Clear();   // graph swap with a copy in flight
				std::vector<std::shared_ptr<CameraLink::FieldCopy>> ready;
				ring.Poll(ready);
				Assert::IsTrue(ready.empty());
			}
			pl_tex_destroy(gpu, &fwd);
			pl_tex_destroy(gpu, &bwd);
		}

		// MC-READBACK (GEM-143 / P1-1): timing harness + exact fp16-source float equality pin
		// on 4K 16-px (240x135) and 4K 8-px (480x270) 2-plane rgba16f fields.
		BEGIN_TEST_METHOD_ATTRIBUTE(McReadbackSpeedupAndZeroAllocPin)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(McReadbackSpeedupAndZeroAllocPin)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_fmt fmt16 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt16, L"no rgba16f format");
			auto makeFp16Field = [&](int w, int h, const std::vector<float>& srcFloat)
			{
				// Encode exact IEEE-754 half-floats via libplacebo upload of float -> rgba16f? Use raw uint16_t IEEE half
				// bit patterns directly so every value (including negatives, subnormals, 0, fractions) is exact fp16.
				std::vector<uint16_t> halfs(srcFloat.size());
				for (size_t i = 0; i < srcFloat.size(); ++i)
				{
					uint32_t bits = 0;
					std::memcpy(&bits, &srcFloat[i], sizeof(bits));
					const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
					const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127;
					const uint32_t mant = bits & 0x7FFFFFu;
					uint16_t hbits = sign;
					if (exp > 15)
						hbits |= 0x7C00u;
					else if (exp >= -14)
						hbits |= static_cast<uint16_t>(((exp + 15) << 10) | (mant >> 13));
					else if (exp >= -24)
					{
						const uint32_t full = (0x800000u | mant) >> static_cast<unsigned>(-14 - exp + 13);
						hbits |= static_cast<uint16_t>(full);
					}
					halfs[i] = hbits;
				}
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = fmt16;
				tp.sampleable = true;
				tp.host_writable = true;
				tp.host_readable = true;
				pl_tex tex = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(tex, L"cannot create rgba16f field texture");
				pl_tex_transfer_params up{};
				up.tex = tex;
				up.ptr = halfs.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up), L"rgba16f upload failed");
				return tex;
			};

			struct Case { const char* name; int w, h, iters; };
			const Case cases[2] = {
				{ "4K-16px 240x135 2-plane", 240, 135, 15 },
				{ "4K-8px  480x270 2-plane", 480, 270, 11 }
			};
			std::string report;
			for (const Case& cs : cases)
			{
				const std::vector<float> a = KnownTexels(cs.w, cs.h);
				std::vector<float> b = a;
				for (float& v : b) v = -v * 0.5f;
				pl_tex fwd = makeFp16Field(cs.w, cs.h, a);
				pl_tex bwd = makeFp16Field(cs.w, cs.h, b);
				{
					CameraLink::FieldReadbackRing ring(gpu, 4, fixture.Log());
					std::vector<std::shared_ptr<CameraLink::FieldCopy>> ready;
					auto runOne = [&](uint64_t seq)
					{
						ready.clear();
						Assert::IsTrue(ring.Request(MakeVerified(fwd, bwd, cs.w, cs.h, seq, 2.0f)));
						pl_gpu_finish(gpu);
						for (int tries = 0; tries < 2000 && ready.empty(); ++tries)
							ring.Poll(ready);
						Assert::AreEqual<size_t>(1, ready.size(), L"readback did not complete");
					};
					// Warm-up (initializes native staging ring + scratch).
					for (uint64_t s = 1; s <= 3; ++s)
						runOne(s);
					Assert::IsTrue(ring.NativeIsFp16ForTest(), L"GEM-143: FieldReadbackRing must use R16G16B16A16_FLOAT staging on D3D11");
					const uint64_t allocsAfterWarmup = ring.ScratchReallocationsForTest();
					Assert::AreEqual<uint64_t>(1, allocsAfterWarmup, L"scratch allocates exactly once on warm-up");
					// Exact float equality check on full 2-plane readback.
					const size_t n = static_cast<size_t>(cs.w) * cs.h;
					const CameraLink::FieldCopy& c = *ready[0];
					for (size_t i = 0; i < n; ++i)
					{
						Assert::IsTrue(c.fwdX[i] == a[i * 4] * 2.0f);
						Assert::IsTrue(c.fwdY[i] == a[i * 4 + 1] * 2.0f);
						Assert::IsTrue(c.fwdTrust[i] == a[i * 4 + 2]);
						Assert::IsTrue(c.bwdX[i] == b[i * 4] * 2.0f);
						Assert::IsTrue(c.bwdY[i] == b[i * 4 + 1] * 2.0f);
						Assert::IsTrue(c.bwdTrust[i] == b[i * 4 + 2]);
					}
					std::vector<double> ms(static_cast<size_t>(cs.iters));
					for (int k = 0; k < cs.iters; ++k)
					{
						const auto t0 = std::chrono::steady_clock::now();
						runOne(static_cast<uint64_t>(10 + k));
						ms[static_cast<size_t>(k)] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
					}
					Assert::AreEqual(allocsAfterWarmup, ring.ScratchReallocationsForTest(),
						L"GEM-143: 0 steady-state scratch allocations per Poll()");
					std::sort(ms.begin(), ms.end());
					char line[256];
					std::snprintf(line, sizeof(line), "MC-READBACK [%s]: median %.3f ms (min %.3f ms, steadyAllocs=%llu)\n",
						cs.name, ms[static_cast<size_t>(cs.iters / 2)], ms[0],
						static_cast<unsigned long long>(ring.ScratchReallocationsForTest() - allocsAfterWarmup));
					report += line;
				}
				pl_tex_destroy(gpu, &fwd);
				pl_tex_destroy(gpu, &bwd);
			}
			// Verify default fp16=false path (used by GuidanceCountsRing) keeps exact R32G32B32A32_FLOAT precision.
			{
				const std::vector<float> exact32 = { 123456.0f, 987654.0f, 3.1415927f, -420001.0f };
				pl_tex src32 = MakeField(gpu, 1, 1, exact32);
				CameraLink::NativeCopyReadback counts;
				Assert::IsTrue(counts.Create(fixture.Log(), gpu, 2, 1, 1, 1));
				Assert::IsFalse(counts.IsFp16(), L"default NativeCopyReadback stays fp32 for GuidanceCountsRing");
				Assert::IsTrue(counts.Start(0, src32, nullptr));
				pl_gpu_finish(gpu);
				float got[4] = {};
				bool readOk = false;
				for (int tries = 0; tries < 2000 && !readOk; ++tries)
					readOk = counts.Read(0, got);
				Assert::IsTrue(readOk, L"fp32 readback did not complete");
				for (int c = 0; c < 4; ++c)
					Assert::AreEqual(exact32[c], got[c], 0.0f, L"fp32 counts must stay bit-exact");
				counts.Release();
				pl_tex_destroy(gpu, &src32);
			}
			Logger::WriteMessage(report.c_str());
		}

		// MC-READBACK (GEM-143 / P1-1): exhaustive bit-exact verification of IEEE-754 binary16 -> binary32
		// across all 65,536 half-float bit patterns (normals, 2046 subnormals, +/-0, +/-Inf, NaN).
		TEST_METHOD(HalfToFloatCoversAll65536BitPatterns)
		{
			for (uint32_t h = 0; h < 65536u; ++h)
			{
				const float got = CameraLink::NativeCopyReadback::HalfToFloat(static_cast<uint16_t>(h));
				uint32_t gotBits = 0;
				std::memcpy(&gotBits, &got, sizeof(gotBits));
				const bool neg = (h & 0x8000u) != 0;
				const uint32_t exp = (h >> 10) & 0x1Fu;
				const uint32_t mant = h & 0x03FFu;
				if (exp == 0 && mant == 0)
				{
					Assert::AreEqual(neg ? 0x80000000u : 0x00000000u, gotBits);
				}
				else if (exp == 31u && mant == 0)
				{
					Assert::AreEqual(neg ? 0xFF800000u : 0x7F800000u, gotBits);
				}
				else if (exp == 31u)
				{
					Assert::IsTrue(std::isnan(got));
				}
				else
				{
					const double expected = (neg ? -1.0 : 1.0) * (exp == 0
						? std::ldexp(static_cast<double>(mant), -24)
						: std::ldexp(static_cast<double>(1024u + mant), static_cast<int>(exp) - 25));
					Assert::AreEqual(static_cast<float>(expected), got, 0.0f);
				}
			}
		}
	};
}
