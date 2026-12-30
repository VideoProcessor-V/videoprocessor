// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.chroma_upscale (slot 120): STEADY test suite (ENLARGE-02 section 7).
//   - SteadyChromaCpuTests   (Category: Cpu)     : parity vs enlarge2_vectors.npz (all 6 cases <= 0.1 code), BTB/WTW,
//                                                  active-picture-only no-bar-bleed, 8/12-bit scaling, 4:4:4, 5 negative controls
//   - SteadyChromaGpuTests   (Category: GpuWarp) : parity vs enlarge2_vectors.npz (all 6 cases <= 0.1 code, 5 passes,
//                                                  16-bit integer textures), 3-plane==2-plane, BTB/WTW & bars,
//                                                  default siting fallback, ScratchArena parity, 5 negative controls, invalid/4:4:4
//   - SteadyChromaBenchTests (Category: Bench)   : RTX 3050 Ti / hardware GPU timing at 1080p and 4K with CPU/RAM/GPU telemetry
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/ScratchArena.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/scaling/chroma_upscale/SteadyChroma.h>
#include <VP-V/modules/scaling/chroma_upscale/SteadyChromaGpu.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SteadyChromaTestsNs
{
	using SteadyChroma::ActiveRect;
	using SteadyChroma::Plane;

        // F3-03: avoid hardcoded developer filesystem paths; check VPV_ENLARGE2_VECTORS_PATH first,
        // then fall back to repo-relative test_data/enlarge2_vectors.npz (still hard-asserts if absent).
        constexpr const char* kVectorEnvVar = "VPV_ENLARGE2_VECTORS_PATH";
        constexpr const char* kDefaultRelVectorPath = "test_data/enlarge2_vectors.npz";
	constexpr double kParityToleranceCodes = 0.1;
	constexpr double kPi = 3.14159265358979323846;

        std::string ResolveVectorPath()
        {
                char buf[1024] = {};
                const DWORD n = GetEnvironmentVariableA(kVectorEnvVar, buf, static_cast<DWORD>(sizeof(buf)));
                if (n > 0 && n < sizeof(buf))
                        return std::string(buf, n);
                return std::string(kDefaultRelVectorPath);
        }

	static const char* const kCases[6] = {
		"c422_left",
		"chart_left",
		"face_centred",
		"flat_btb_wtw",
		"pq_topleft",
		"text_left"
	};

	void LogLine(const std::string& s)
	{
		Logger::WriteMessage((s + "\n").c_str());
	}

	std::wstring Wide(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}

	// =========================================================================
	// Minimal self-contained ZIP/DEFLATE (RFC 1951) + .npy loader (zero deps)
	// =========================================================================
	namespace Npz
	{
		struct BitReader
		{
			const uint8_t* data;
			size_t size;
			size_t bytePos = 0;
			uint32_t bitBuf = 0;
			int bitCnt = 0;

			uint32_t ReadBits(int n)
			{
				while (bitCnt < n)
				{
					const uint32_t b = (bytePos < size) ? data[bytePos++] : 0u;
					bitBuf |= (b << bitCnt);
					bitCnt += 8;
				}
				const uint32_t v = bitBuf & ((n == 32) ? 0xffffffffu : ((1u << n) - 1u));
				bitBuf >>= n;
				bitCnt -= n;
				return v;
			}
			void AlignByte()
			{
				const int drop = bitCnt & 7;
				bitBuf >>= drop;
				bitCnt -= drop;
			}
		};

		struct HuffTable
		{
			static constexpr int kMaxBits = 15;
			int counts[kMaxBits + 1]{};
			std::vector<int> symbols;

			bool Build(const int* lengths, int numSyms)
			{
				for (int i = 0; i <= kMaxBits; ++i) counts[i] = 0;
				for (int i = 0; i < numSyms; ++i)
				{
					if (lengths[i] < 0 || lengths[i] > kMaxBits) return false;
					counts[lengths[i]]++;
				}
				if (counts[0] == numSyms) { symbols.clear(); return true; }
				int offs[kMaxBits + 1]{};
				for (int len = 1; len < kMaxBits; ++len)
					offs[len + 1] = offs[len] + counts[len];
				symbols.assign(static_cast<size_t>(numSyms), 0);
				for (int sym = 0; sym < numSyms; ++sym)
				{
					const int len = lengths[sym];
					if (len != 0)
						symbols[static_cast<size_t>(offs[len]++)] = sym;
				}
				return true;
			}

			int Decode(BitReader& br) const
			{
				int code = 0;
				int first = 0;
				int index = 0;
				for (int len = 1; len <= kMaxBits; ++len)
				{
					code |= static_cast<int>(br.ReadBits(1));
					const int count = counts[len];
					if (code - count < first)
						return symbols[static_cast<size_t>(index + (code - first))];
					index += count;
					first += count;
					first <<= 1;
					code <<= 1;
				}
				return -1;
			}
		};

		bool InflateRaw(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t expectedLen)
		{
			static const int kLenBase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
			static const int kLenExtra[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
			static const int kDistBase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
			static const int kDistExtra[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
			static const int kOrder[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };

			out.clear();
			out.reserve(expectedLen);
			BitReader br{ src, srcLen };
			int bfinal = 0;
			do
			{
				bfinal = static_cast<int>(br.ReadBits(1));
				const int btype = static_cast<int>(br.ReadBits(2));
				if (btype == 0)
				{
					br.AlignByte();
					if (br.bytePos + 4 > br.size) return false;
					const uint16_t len = static_cast<uint16_t>(br.data[br.bytePos] | (br.data[br.bytePos + 1] << 8));
					const uint16_t nlen = static_cast<uint16_t>(br.data[br.bytePos + 2] | (br.data[br.bytePos + 3] << 8));
					br.bytePos += 4;
					if ((len ^ nlen) != 0xffffu || br.bytePos + len > br.size) return false;
					out.insert(out.end(), br.data + br.bytePos, br.data + br.bytePos + len);
					br.bytePos += len;
					continue;
				}
				HuffTable litLen, dist;
				if (btype == 1)
				{
					int ll[288], dl[32];
					for (int i = 0; i <= 143; ++i) ll[i] = 8;
					for (int i = 144; i <= 255; ++i) ll[i] = 9;
					for (int i = 256; i <= 279; ++i) ll[i] = 7;
					for (int i = 280; i <= 287; ++i) ll[i] = 8;
					for (int i = 0; i < 32; ++i) dl[i] = 5;
					if (!litLen.Build(ll, 288) || !dist.Build(dl, 32)) return false;
				}
				else if (btype == 2)
				{
					const int hlit = static_cast<int>(br.ReadBits(5)) + 257;
					const int hdist = static_cast<int>(br.ReadBits(5)) + 1;
					const int hclen = static_cast<int>(br.ReadBits(4)) + 4;
					if (hlit > 286 || hdist > 30) return false;
					int clen[19]{};
					for (int i = 0; i < hclen; ++i)
						clen[kOrder[i]] = static_cast<int>(br.ReadBits(3));
					HuffTable codeHuff;
					if (!codeHuff.Build(clen, 19)) return false;
					std::vector<int> lengths(static_cast<size_t>(hlit + hdist), 0);
					int idx = 0;
					while (idx < hlit + hdist)
					{
						const int sym = codeHuff.Decode(br);
						if (sym < 0) return false;
						if (sym < 16)
						{
							lengths[static_cast<size_t>(idx++)] = sym;
						}
						else if (sym == 16)
						{
							if (idx == 0) return false;
							const int rep = static_cast<int>(br.ReadBits(2)) + 3;
							const int val = lengths[static_cast<size_t>(idx - 1)];
							for (int r = 0; r < rep && idx < hlit + hdist; ++r) lengths[static_cast<size_t>(idx++)] = val;
						}
						else if (sym == 17)
						{
							const int rep = static_cast<int>(br.ReadBits(3)) + 3;
							for (int r = 0; r < rep && idx < hlit + hdist; ++r) lengths[static_cast<size_t>(idx++)] = 0;
						}
						else
						{
							const int rep = static_cast<int>(br.ReadBits(7)) + 11;
							for (int r = 0; r < rep && idx < hlit + hdist; ++r) lengths[static_cast<size_t>(idx++)] = 0;
						}
					}
					if (!litLen.Build(lengths.data(), hlit) || !dist.Build(lengths.data() + hlit, hdist)) return false;
				}
				else
				{
					return false;
				}

				for (;;)
				{
					const int sym = litLen.Decode(br);
					if (sym < 0) return false;
					if (sym < 256)
					{
						out.push_back(static_cast<uint8_t>(sym));
					}
					else if (sym == 256)
					{
						break;
					}
					else
					{
						const int li = sym - 257;
						if (li < 0 || li >= 29) return false;
						const int length = kLenBase[li] + static_cast<int>(br.ReadBits(kLenExtra[li]));
						const int di = dist.Decode(br);
						if (di < 0 || di >= 30) return false;
						const int distance = kDistBase[di] + static_cast<int>(br.ReadBits(kDistExtra[di]));
						if (distance <= 0 || static_cast<size_t>(distance) > out.size()) return false;
						for (int k = 0; k < length; ++k)
							out.push_back(out[out.size() - static_cast<size_t>(distance)]);
					}
				}
			} while (!bfinal);
			return true;
		}

		struct Array
		{
			std::vector<int> shape;
			std::vector<double> data;
		};

		uint16_t Rd16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
		uint32_t Rd32(const uint8_t* p)
		{
			return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
				(static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
		}
		uint64_t Rd64(const uint8_t* p)
		{
			return static_cast<uint64_t>(Rd32(p)) | (static_cast<uint64_t>(Rd32(p + 4)) << 32);
		}

		bool ParseNpy(const std::vector<uint8_t>& buf, Array& out)
		{
			if (buf.size() < 10 || std::memcmp(buf.data(), "\x93NUMPY", 6) != 0) return false;
			const uint8_t major = buf[6];
			size_t headerLen = 0, headerPos = 0;
			if (major == 1)
			{
				headerLen = Rd16(buf.data() + 8);
				headerPos = 10;
			}
			else
			{
				if (buf.size() < 12) return false;
				headerLen = Rd32(buf.data() + 8);
				headerPos = 12;
			}
			if (headerPos + headerLen > buf.size()) return false;
			const std::string hdr(reinterpret_cast<const char*>(buf.data() + headerPos), headerLen);
			const bool isF4 = hdr.find("<f4") != std::string::npos;
			const bool isF8 = hdr.find("<f8") != std::string::npos;
			if (!isF4 && !isF8) return false;

			const size_t sp = hdr.find('(');
			const size_t ep = hdr.find(')', sp == std::string::npos ? 0 : sp);
			if (sp == std::string::npos || ep == std::string::npos) return false;
			out.shape.clear();
			size_t count = 1;
			std::string s = hdr.substr(sp + 1, ep - sp - 1);
			size_t pos = 0;
			while (pos < s.size())
			{
				while (pos < s.size() && (s[pos] == ' ' || s[pos] == ',')) ++pos;
				if (pos >= s.size()) break;
				size_t end = pos;
				while (end < s.size() && s[end] >= '0' && s[end] <= '9') ++end;
				if (end == pos) break;
				const int dim = std::stoi(s.substr(pos, end - pos));
				out.shape.push_back(dim);
				count *= static_cast<size_t>(dim);
				pos = end;
			}

			const size_t dataPos = headerPos + headerLen;
			const size_t elemBytes = isF8 ? 8u : 4u;
			if (dataPos + count * elemBytes > buf.size()) return false;
			out.data.resize(count);
			for (size_t i = 0; i < count; ++i)
			{
				if (isF8)
				{
					double v = 0.0;
					std::memcpy(&v, buf.data() + dataPos + i * 8u, 8u);
					out.data[i] = v;
				}
				else
				{
					float v = 0.0f;
					std::memcpy(&v, buf.data() + dataPos + i * 4u, 4u);
					out.data[i] = static_cast<double>(v);
				}
			}
			return true;
		}

		bool Load(const char* path, std::map<std::string, Array>& arrays)
		{
			arrays.clear();
			std::ifstream f(path, std::ios::binary);
			if (!f) return false;
			const std::vector<uint8_t> zip((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
			size_t pos = 0;
			while (pos + 30 <= zip.size())
			{
				const uint32_t sig = Rd32(zip.data() + pos);
				if (sig != 0x04034b50u) break;
				const uint16_t method = Rd16(zip.data() + pos + 8);
				uint64_t compSize = Rd32(zip.data() + pos + 18);
				uint64_t uncompSize = Rd32(zip.data() + pos + 22);
				const uint16_t nameLen = Rd16(zip.data() + pos + 26);
				const uint16_t extraLen = Rd16(zip.data() + pos + 28);
				const size_t extraOff = pos + 30 + nameLen;
				const size_t dataOff = extraOff + extraLen;
				if (dataOff > zip.size()) return false;
				// Handle ZIP64 extended information extra field (0x0001) written by numpy.savez_compressed.
				if (compSize == 0xffffffffu || uncompSize == 0xffffffffu)
				{
					size_t ep = extraOff;
					while (ep + 4 <= dataOff)
					{
						const uint16_t id = Rd16(zip.data() + ep);
						const uint16_t sz = Rd16(zip.data() + ep + 2);
						ep += 4;
						if (ep + sz > dataOff) return false;
						if (id == 0x0001u)
						{
							size_t z = ep;
							if (uncompSize == 0xffffffffu && z + 8 <= ep + sz) { uncompSize = Rd64(zip.data() + z); z += 8; }
							if (compSize == 0xffffffffu && z + 8 <= ep + sz) { compSize = Rd64(zip.data() + z); z += 8; }
							break;
						}
						ep += sz;
					}
				}
				if (compSize > zip.size() || dataOff + static_cast<size_t>(compSize) > zip.size()) return false;
				std::string name(reinterpret_cast<const char*>(zip.data() + pos + 30), nameLen);
				if (name.size() > 4 && name.compare(name.size() - 4, 4, ".npy") == 0)
					name.resize(name.size() - 4);

				std::vector<uint8_t> raw;
				if (method == 0)
					raw.assign(zip.begin() + static_cast<ptrdiff_t>(dataOff), zip.begin() + static_cast<ptrdiff_t>(dataOff + static_cast<size_t>(compSize)));
				else if (method == 8)
				{
					if (!InflateRaw(zip.data() + dataOff, static_cast<size_t>(compSize), raw, static_cast<size_t>(uncompSize))) return false;
				}
				else
					return false;

				Array arr;
				if (!ParseNpy(raw, arr)) return false;
				arrays[name] = std::move(arr);
				pos = dataOff + static_cast<size_t>(compSize);
			}
			return !arrays.empty();
		}
	}

	struct VectorCase
	{
		std::string name;
		Plane Y, Cb, Cr, refCb, refCr;
		double sx = 0.0, sy = 0.5;
		double shiftX() const { return sx - 0.5; }
		double shiftY() const { return sy - 0.5; }
	};

	std::vector<VectorCase> LoadAllCases()
	{
                const std::string vectorPath = ResolveVectorPath();
		std::map<std::string, Npz::Array> map;
                const std::wstring errMsg = Wide("Failed to load enlarge2_vectors.npz from '" + vectorPath +
                        "' (set " + std::string(kVectorEnvVar) + " or place at " + std::string(kDefaultRelVectorPath) + ")");
                Assert::IsTrue(Npz::Load(vectorPath.c_str(), map), errMsg.c_str());
		std::vector<VectorCase> cases;
		for (const char* name : kCases)
		{
			const auto& aY = map.at(std::string(name) + "_Y");
			const auto& aC = map.at(std::string(name) + "_C");
			const auto& aS = map.at(std::string(name) + "_siting");
			const auto& aO = map.at(std::string(name) + "_out");
			Assert::AreEqual<size_t>(2, aY.shape.size());
			Assert::AreEqual<size_t>(3, aC.shape.size());
			Assert::AreEqual(2, aC.shape[0]);
			Assert::AreEqual<size_t>(3, aO.shape.size());
			Assert::AreEqual(2, aO.shape[0]);
			Assert::AreEqual<size_t>(2, aS.data.size());

			VectorCase vc;
			vc.name = name;
			vc.sx = aS.data[0];
			vc.sy = aS.data[1];
			const int H = aY.shape[0], W = aY.shape[1];
			const int ch = aC.shape[1], cw = aC.shape[2];
			vc.Y = Plane(W, H);
			vc.Cb = Plane(cw, ch);
			vc.Cr = Plane(cw, ch);
			vc.refCb = Plane(W, H);
			vc.refCr = Plane(W, H);
			vc.Y.v = aY.data;
			const size_t cSize = static_cast<size_t>(cw) * static_cast<size_t>(ch);
			const size_t lSize = static_cast<size_t>(W) * static_cast<size_t>(H);
			vc.Cb.v.assign(aC.data.begin(), aC.data.begin() + static_cast<ptrdiff_t>(cSize));
			vc.Cr.v.assign(aC.data.begin() + static_cast<ptrdiff_t>(cSize), aC.data.begin() + static_cast<ptrdiff_t>(2 * cSize));
			vc.refCb.v.assign(aO.data.begin(), aO.data.begin() + static_cast<ptrdiff_t>(lSize));
			vc.refCr.v.assign(aO.data.begin() + static_cast<ptrdiff_t>(lSize), aO.data.begin() + static_cast<ptrdiff_t>(2 * lSize));
			cases.push_back(std::move(vc));
		}
		return cases;
	}

	double MaxAbsDiff(const Plane& a, const Plane& b)
	{
		Assert::AreEqual(a.w, b.w);
		Assert::AreEqual(a.h, b.h);
		double mx = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			mx = (std::max)(mx, std::fabs(a.v[i] - b.v[i]));
		return mx;
	}

	// =========================================================================
	// Exact ENLARGE-01 SELF baseline (ref_enlarge.py::SELF) for negative control #5
	// =========================================================================
	namespace SelfRef
	{
		double L3(double d)
		{
			const double ad = std::fabs(d);
			if (ad >= 3.0) return 0.0;
			const double s1 = (ad < 1e-12) ? 1.0 : std::sin(kPi * ad) / (kPi * ad);
			const double ad3 = ad / 3.0;
			const double s2 = (ad3 < 1e-12) ? 1.0 : std::sin(kPi * ad3) / (kPi * ad3);
			return s1 * s2;
		}
		int Cl(int v, int n) { return v < 0 ? 0 : (v >= n ? n - 1 : v); }
		using K = double (*)(double);

		Plane ResX(const Plane& A, const std::vector<double>& c, K k, double step, double rad)
		{
			const int ow = static_cast<int>(c.size()), r = static_cast<int>(std::ceil(rad * step)) + 1;
			Plane o(ow, A.h);
			for (int y = 0; y < A.h; ++y)
				for (int x = 0; x < ow; ++x)
				{
					const int i0 = static_cast<int>(std::floor(c[static_cast<size_t>(x)]));
					double acc = 0.0, W = 0.0;
					for (int j = -r; j <= r; ++j)
					{
						const double w = k((static_cast<double>(i0 + j) - c[static_cast<size_t>(x)]) / step);
						acc += A.at(Cl(i0 + j, A.w), y) * w;
						W += w;
					}
					o.at(x, y) = acc / W;
				}
			return o;
		}
		Plane ResY(const Plane& A, const std::vector<double>& c, K k, double step, double rad)
		{
			const int oh = static_cast<int>(c.size()), r = static_cast<int>(std::ceil(rad * step)) + 1;
			Plane o(A.w, oh);
			for (int y = 0; y < oh; ++y)
			{
				const int i0 = static_cast<int>(std::floor(c[static_cast<size_t>(y)]));
				double W = 0.0;
				for (int j = -r; j <= r; ++j) W += k((static_cast<double>(i0 + j) - c[static_cast<size_t>(y)]) / step);
				for (int x = 0; x < A.w; ++x)
				{
					double acc = 0.0;
					for (int j = -r; j <= r; ++j)
						acc += A.at(x, Cl(i0 + j, A.h)) * k((static_cast<double>(i0 + j) - c[static_cast<size_t>(y)]) / step);
					o.at(x, y) = acc / W;
				}
			}
			return o;
		}
		Plane Shrink(const Plane& A, double sx, double sy, int fy, K k, double rad)
		{
			const int ow = (A.w + 1) / 2;
			std::vector<double> cx(static_cast<size_t>(ow));
			for (int i = 0; i < ow; ++i) cx[static_cast<size_t>(i)] = i * 2.0 + sx;
			Plane t = ResX(A, cx, k, 2.0, rad);
			if (fy == 1) return t;
			const int oh = (A.h + 1) / 2;
			std::vector<double> cy(static_cast<size_t>(oh));
			for (int j = 0; j < oh; ++j) cy[static_cast<size_t>(j)] = j * 2.0 + sy;
			return ResY(t, cy, k, 2.0, rad);
		}
		Plane Enlarge(const Plane& A, int H, int W, double sx, double sy, int fy, K k, double rad)
		{
			std::vector<double> cx(static_cast<size_t>(W));
			for (int x = 0; x < W; ++x) cx[static_cast<size_t>(x)] = (x - sx) * 0.5;
			Plane t = ResX(A, cx, k, 1.0, rad);
			if (fy == 1) return t;
			std::vector<double> cy(static_cast<size_t>(H));
			for (int y = 0; y < H; ++y) cy[static_cast<size_t>(y)] = (y - sy) * 0.5;
			return ResY(t, cy, k, 1.0, rad);
		}
		Plane Blur(const Plane& A, const double* k, int len)
		{
			const int r = len / 2;
			Plane h(A.w, A.h), o(A.w, A.h);
			for (int y = 0; y < A.h; ++y)
				for (int x = 0; x < A.w; ++x)
				{
					double a = 0.0;
					for (int j = 0; j < len; ++j) a += k[j] * A.at(Cl(x + j - r, A.w), y);
					h.at(x, y) = a;
				}
			for (int y = 0; y < A.h; ++y)
				for (int x = 0; x < A.w; ++x)
				{
					double a = 0.0;
					for (int j = 0; j < len; ++j) a += k[j] * h.at(x, Cl(y + j - r, A.h));
					o.at(x, y) = a;
				}
			return o;
		}
		Plane Slope(const Plane& yl, const Plane& C)
		{
			static const double B3[3] = { 0.25, 0.5, 0.25 };
			Plane y0(yl.w, yl.h), c0(yl.w, yl.h);
			for (size_t i = 0; i < yl.v.size(); ++i) { y0.v[i] = yl.v[i] - 512.0; c0.v[i] = C.v[i] - 512.0; }
			const Plane by = Blur(y0, B3, 3), bc = Blur(c0, B3, 3);
			Plane y(yl.w, yl.h), c(yl.w, yl.h), yc(yl.w, yl.h), yy(yl.w, yl.h);
			for (size_t i = 0; i < yl.v.size(); ++i)
			{
				y.v[i] = y0.v[i] - by.v[i];
				c.v[i] = c0.v[i] - bc.v[i];
				yc.v[i] = y.v[i] * c.v[i];
				yy.v[i] = y.v[i] * y.v[i];
			}
			const Plane my = Blur(y, B3, 3), mc = Blur(c, B3, 3), myc = Blur(yc, B3, 3), myy = Blur(yy, B3, 3);
			Plane a(yl.w, yl.h);
			for (size_t i = 0; i < yl.v.size(); ++i)
				a.v[i] = (myc.v[i] - my.v[i] * mc.v[i]) / (myy.v[i] - my.v[i] * my.v[i] + 4.0);
			return a;
		}
		Plane RunOne(const Plane& C, const Plane& Y, const Plane& yl, double sx, double sy, int fy)
		{
			static const double B5[5] = { 0.0625, 0.25, 0.375, 0.25, 0.0625 };
			const int H = Y.h, W = Y.w, h = C.h, w = C.w;
			const Plane b = Enlarge(C, H, W, sx, sy, fy, L3, 3.0);
			const Plane aUp = Enlarge(Slope(yl, C), H, W, sx, sy, fy, SteadyChroma::KernelLin, 1.0);
			const Plane ylUp = Enlarge(yl, H, W, sx, sy, fy, L3, 3.0);
			Plane p(W, H);
			for (size_t i = 0; i < p.v.size(); ++i) p.v[i] = aUp.v[i] * (Y.v[i] - ylUp.v[i]);

			// strength one size lower
			const Plane C2 = Shrink(C, sx, sy, 2, SteadyChroma::KernelCub, 2.0);
			const Plane y2 = Shrink(yl, sx, sy, 2, SteadyChroma::KernelHerm, 1.0);
			const Plane b2 = Enlarge(C2, h, w, sx, sy, 2, L3, 3.0);
			const Plane a2 = Enlarge(Slope(y2, C2), h, w, sx, sy, 2, SteadyChroma::KernelLin, 1.0);
			const Plane y2u = Enlarge(y2, h, w, sx, sy, 2, L3, 3.0);
			const int ht = (h + 7) / 8, wt = (w + 7) / 8;
			Plane tN(wt, ht), tD(wt, ht);
			double gN = 0.0, gD = 0.0;
			for (int ty = 0; ty < ht; ++ty)
				for (int tx = 0; tx < wt; ++tx)
				{
					double sn = 0.0, sd = 0.0;
					for (int ly = 0; ly < 8; ++ly)
						for (int lx = 0; lx < 8; ++lx)
						{
							const int x = (std::min)(tx * 8 + lx, w - 1);
							const int y = (std::min)(ty * 8 + ly, h - 1);
							const double pp = a2.at(x, y) * (yl.at(x, y) - y2u.at(x, y));
							const double dd = C.at(x, y) - b2.at(x, y);
							sn += pp * dd;
							sd += pp * pp;
						}
					tN.at(tx, ty) = sn / 64.0;
					tD.at(tx, ty) = sd / 64.0;
					gN += tN.at(tx, ty);
					gD += tD.at(tx, ty);
				}
			gN /= static_cast<double>(ht * wt);
			gD /= static_cast<double>(ht * wt);
			const Plane bN = Blur(tN, B5, 5), bD = Blur(tD, B5, 5);
			Plane Mt(wt, ht);
			for (size_t i = 0; i < Mt.v.size(); ++i)
			{
				const double v = (bN.v[i] + 0.02 * gN) / (bD.v[i] + 0.02 * gD + 1.0);
				Mt.v[i] = std::pow((std::max)(0.0, (std::min)(1.0, v)), 1.5);
			}
			std::vector<double> ux(static_cast<size_t>(W)), vy(static_cast<size_t>(H));
			for (int x = 0; x < W; ++x) ux[static_cast<size_t>(x)] = ((x - sx) * 0.5 + 0.5) / 8.0 - 0.5;
			for (int y = 0; y < H; ++y) vy[static_cast<size_t>(y)] = ((y - sy) / fy + 0.5) / 8.0 - 0.5;
			const Plane M = ResY(ResX(Mt, ux, SteadyChroma::KernelLin, 1.0, 1.0), vy, SteadyChroma::KernelLin, 1.0, 1.0);

			Plane o(W, H);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const int x0 = static_cast<int>(std::floor((x - sx) * 0.5 + 1e-9));
					const int y0 = static_cast<int>(std::floor((y - sy) / fy + 1e-9));
					double lo = 1e30, hi = -1e30;
					for (int j = 0; j < 2; ++j)
						for (int i = 0; i < 2; ++i)
						{
							const double q = C.at(Cl(x0 + i, w), Cl(y0 + j, h));
							lo = (std::min)(lo, q);
							hi = (std::max)(hi, q);
						}
					const double bc = (std::max)(lo, (std::min)(hi, b.at(x, y)));
					const double z = 0.5 * (hi - lo) + 1.0;
					o.at(x, y) = (std::max)(lo - z, (std::min)(hi + z, bc + M.at(x, y) * p.at(x, y)));
				}
			return o;
		}
		SteadyChroma::Result Run(const VectorCase& vc)
		{
			const int fy = (vc.Y.h > 1.5 * vc.Cb.h) ? 2 : 1;
			const double sy = (fy == 2) ? vc.sy : 0.0;
			const Plane yl = Shrink(vc.Y, vc.sx, sy, fy, SteadyChroma::KernelHerm, 1.0);
			SteadyChroma::Result r;
			r.cb = RunOne(vc.Cb, vc.Y, yl, vc.sx, sy, fy);
			r.cr = RunOne(vc.Cr, vc.Y, yl, vc.sx, sy, fy);
			r.status = "ok";
			return r;
		}
	}

	// =========================================================================
	// GPU helpers
	// =========================================================================
	struct GpuDevice
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_dispatch dispatch = nullptr;
		std::string adapterName;

		~GpuDevice()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			log = pl_log_create(PL_API_VER, &lp);
			const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&adapterName);
			LogLine("SteadyChroma GPU device: " + adapterName);
			d3d11 = pl_d3d11_create(log, &params);
			if (!d3d11) return false;
			dispatch = pl_dispatch_create(log, d3d11->gpu);
			return dispatch != nullptr;
		}
		pl_gpu Gpu() const { return d3d11->gpu; }
	};

	struct ScopedTex
	{
		pl_gpu gpu;
		pl_tex tex = nullptr;
		ScopedTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~ScopedTex() { if (tex && gpu) pl_tex_destroy(gpu, &tex); }
	};

	struct ScopedModule
	{
		pl_gpu gpu;
		SteadyChroma::Gpu::Module& mod;
		ScopedModule(pl_gpu g, SteadyChroma::Gpu::Module& m) : gpu(g), mod(m) {}
		~ScopedModule() { if (gpu) mod.Release(gpu); }
	};

	uint16_t Code10ToP010(double v)
	{
		return static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(v * 64.0))));
	}

	pl_tex UploadR16(pl_gpu gpu, const Plane& y)
	{
		std::vector<uint16_t> buf(y.v.size());
		for (size_t i = 0; i < buf.size(); ++i) buf[i] = Code10ToP010(y.v[i]);
		pl_tex_params p{};
		p.w = y.w; p.h = y.h; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = buf.data();
		return pl_tex_create(gpu, &p);
	}

	pl_tex UploadRg16(pl_gpu gpu, const Plane& cb, const Plane& cr)
	{
		std::vector<uint16_t> buf(cb.v.size() * 2);
		for (size_t i = 0; i < cb.v.size(); ++i) { buf[i * 2] = Code10ToP010(cb.v[i]); buf[i * 2 + 1] = Code10ToP010(cr.v[i]); }
		pl_tex_params p{};
		p.w = cb.w; p.h = cb.h; p.format = pl_find_named_fmt(gpu, "rg16"); p.sampleable = true; p.initial_data = buf.data();
		return pl_tex_create(gpu, &p);
	}

	bool DownloadRg16ToPlanes(pl_gpu gpu, pl_tex tex, Plane& cb, Plane& cr)
	{
		const pl_fmt fmt = tex->params.format;
		if (!fmt || fmt->type != PL_FMT_UNORM || fmt->component_depth[0] != 16 || fmt->num_components < 2)
			return false;
		const int w = tex->params.w, h = tex->params.h, comps = fmt->num_components;
		pl_tex_params rp{};
		rp.w = w; rp.h = h; rp.format = fmt; rp.host_readable = true; rp.blit_dst = true;
		pl_tex readTex = pl_tex_create(gpu, &rp);
		if (!readTex) return false;
		ScopedTex guard(gpu, readTex);
		pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readTex;
		pl_tex_blit(gpu, &bp);
		std::vector<uint16_t> raw(static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(comps));
		pl_tex_transfer_params tp{}; tp.tex = readTex; tp.ptr = raw.data();
		if (!pl_tex_download(gpu, &tp)) return false;
		cb = Plane(w, h);
		cr = Plane(w, h);
		for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i)
		{
			cb.v[i] = static_cast<double>(raw[i * comps + 0]) / 64.0;
			cr.v[i] = static_cast<double>(raw[i * comps + 1]) / 64.0;
		}
		return true;
	}

	pl_frame MakeFrame2(pl_tex luma, pl_tex chroma, double shiftX, double shiftY, bool isPq = false)
	{
		pl_frame f{};
		f.num_planes = 2;
		f.planes[0].texture = luma; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		f.planes[1].texture = chroma; f.planes[1].components = 2;
		f.planes[1].component_mapping[0] = PL_CHANNEL_CB; f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
		f.planes[1].shift_x = static_cast<float>(shiftX);
		f.planes[1].shift_y = static_cast<float>(shiftY);
		f.repr.sys = isPq ? PL_COLOR_SYSTEM_BT_2020_NC : PL_COLOR_SYSTEM_BT_709;
		f.repr.levels = PL_COLOR_LEVELS_LIMITED;
		f.repr.bits.sample_depth = 16;
		f.repr.bits.color_depth = 10;
		f.repr.bits.bit_shift = 6;
		f.color = pl_color_space_bt709;
		if (isPq)
		{
			f.color.primaries = PL_COLOR_PRIM_BT_2020;
			f.color.transfer = PL_COLOR_TRC_PQ;
		}
		return f;
	}

	pl_frame MakeFrame3(pl_tex luma, pl_tex cb, pl_tex cr, double shiftX, double shiftY)
	{
		pl_frame f{};
		f.num_planes = 3;
		f.planes[0].texture = luma; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		f.planes[1].texture = cb; f.planes[1].components = 1; f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
		f.planes[2].texture = cr; f.planes[2].components = 1; f.planes[2].component_mapping[0] = PL_CHANNEL_CR;
		for (int i = 1; i < 3; ++i)
		{
			f.planes[i].shift_x = static_cast<float>(shiftX);
			f.planes[i].shift_y = static_cast<float>(shiftY);
		}
		f.repr.sys = PL_COLOR_SYSTEM_BT_709;
		f.repr.levels = PL_COLOR_LEVELS_LIMITED;
		f.repr.bits.sample_depth = 16;
		f.repr.bits.color_depth = 10;
		f.repr.bits.bit_shift = 6;
		f.color = pl_color_space_bt709;
		return f;
	}

	void BuildSyntheticScene(int W, int H, int cw, int ch, Plane& Y, Plane& Cb, Plane& Cr)
	{
		Y = Plane(W, H);
		Cb = Plane(cw, ch);
		Cr = Plane(cw, ch);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
				Y.at(x, y) = 480.0 + 220.0 * std::tanh((x * 0.7 + y * 0.5 - 60.0) / 1.5) +
					90.0 * std::sin(2.0 * kPi * x / 17.0) * std::cos(2.0 * kPi * y / 23.0);
		for (int y = 0; y < ch; ++y)
			for (int x = 0; x < cw; ++x)
			{
				const double l = Y.at((std::min)(x * 2, W - 1), (std::min)(y * 2, H - 1));
				Cb.at(x, y) = 512.0 + 0.35 * (l - 480.0) + 18.0 * std::sin(2.0 * kPi * x / 19.0);
				Cr.at(x, y) = 512.0 - 0.28 * (l - 480.0) + 14.0 * std::cos(2.0 * kPi * y / 21.0);
			}
	}

	// =========================================================================
	// CPU Tests
	// =========================================================================
	TEST_CLASS(SteadyChromaCpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyCpuMatchesAllSixVectorsWithin01Code)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyCpuMatchesAllSixVectorsWithin01Code)
		{
			const auto cases = LoadAllCases();
			Assert::AreEqual<size_t>(6, cases.size());
			for (const auto& vc : cases)
			{
				const auto res = SteadyChroma::Upsample(vc.Y, vc.Cb, vc.Cr, vc.shiftX(), vc.shiftY());
				Assert::AreEqual(std::string("ok"), res.status, Wide(vc.name).c_str());
				const double eCb = MaxAbsDiff(res.cb, vc.refCb);
				const double eCr = MaxAbsDiff(res.cr, vc.refCr);
				const double mx = (std::max)(eCb, eCr);
				char msg[160];
				std::snprintf(msg, sizeof msg, "CPU %s: max_err=%.6f (Cb=%.6f, Cr=%.6f)", vc.name.c_str(), mx, eCb, eCr);
				LogLine(msg);
				Assert::IsTrue(mx <= kParityToleranceCodes, Wide(msg).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyCpuPreservesBtbAndWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyCpuPreservesBtbAndWtw)
		{
			Plane Y(64, 48, 20.0), Cb(32, 24, 16.0), Cr(32, 24, 1008.0);
			for (int y = 0; y < 48; ++y)
				for (int x = 32; x < 64; ++x) Y.at(x, y) = 1005.0;
			const auto res = SteadyChroma::Upsample(Y, Cb, Cr, -0.5, 0.0);
			Assert::AreEqual(std::string("ok"), res.status);
			Assert::IsTrue(MaxAbsDiff(res.cb, Plane(64, 48, 16.0)) < 1e-6, L"BTB chroma 16 was clipped");
			Assert::IsTrue(MaxAbsDiff(res.cr, Plane(64, 48, 1008.0)) < 1e-6, L"WTW chroma 1008 was clipped");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyCpuActivePictureOnlyNoBarBleed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyCpuActivePictureOnlyNoBarBleed)
		{
			Plane picY, picCb, picCr;
			BuildSyntheticScene(96, 64, 48, 32, picY, picCb, picCr);
			const auto standalone = SteadyChroma::Upsample(picY, picCb, picCr, -0.5, 0.0);
			Assert::AreEqual(std::string("ok"), standalone.status);

			constexpr int padL = 16, padT = 16, padR = 16, padB = 16;
			Plane Y(96 + padL + padR, 64 + padT + padB, 16.0);
			Plane Cb(48 + 16, 32 + 16, 16.0);
			Plane Cr(48 + 16, 32 + 16, 1000.0);
			for (int y = 0; y < 64; ++y)
				for (int x = 0; x < 96; ++x) Y.at(padL + x, padT + y) = picY.at(x, y);
			for (int y = 0; y < 32; ++y)
				for (int x = 0; x < 48; ++x)
				{
					Cb.at(8 + x, 8 + y) = picCb.at(x, y);
					Cr.at(8 + x, 8 + y) = picCr.at(x, y);
				}

			const ActiveRect act{ padL, padT, padL + 96, padT + 64 };
			const auto padded = SteadyChroma::Upsample(Y, Cb, Cr, -0.5, 0.0, act);
			Assert::AreEqual(std::string("ok"), padded.status);
			double maxAct = 0.0, maxBar = 0.0;
			for (int y = 0; y < Y.h; ++y)
				for (int x = 0; x < Y.w; ++x)
				{
					if (x >= act.left && x < act.right && y >= act.top && y < act.bottom)
					{
						maxAct = (std::max)(maxAct, std::fabs(padded.cb.at(x, y) - standalone.cb.at(x - padL, y - padT)));
						maxAct = (std::max)(maxAct, std::fabs(padded.cr.at(x, y) - standalone.cr.at(x - padL, y - padT)));
					}
					else
					{
						maxBar = (std::max)(maxBar, std::fabs(padded.cb.at(x, y) - 16.0));
						maxBar = (std::max)(maxBar, std::fabs(padded.cr.at(x, y) - 1000.0));
					}
				}
			Assert::IsTrue(maxAct < 1e-6, L"Bars bled into active picture");
			Assert::IsTrue(maxBar < 1e-6, L"Active picture bled into bars");

			// Negative control (SUBAGENT-RULES §3): same bar-padded input with unprotected ActiveRect{} MUST bleed across the boundary.
			const auto unprotected = SteadyChroma::Upsample(Y, Cb, Cr, -0.5, 0.0, ActiveRect{});
			Assert::AreEqual(std::string("ok"), unprotected.status);
			double maxNegAct = 0.0, maxNegBar = 0.0;
			for (int y = 0; y < Y.h; ++y)
				for (int x = 0; x < Y.w; ++x)
				{
					if (x >= act.left && x < act.right && y >= act.top && y < act.bottom)
					{
						maxNegAct = (std::max)(maxNegAct, std::fabs(unprotected.cb.at(x, y) - standalone.cb.at(x - padL, y - padT)));
						maxNegAct = (std::max)(maxNegAct, std::fabs(unprotected.cr.at(x, y) - standalone.cr.at(x - padL, y - padT)));
					}
					else
					{
						maxNegBar = (std::max)(maxNegBar, std::fabs(unprotected.cb.at(x, y) - 16.0));
						maxNegBar = (std::max)(maxNegBar, std::fabs(unprotected.cr.at(x, y) - 1000.0));
					}
				}
			Assert::IsTrue(maxNegAct > 1.0 && maxNegBar > 1.0, L"Negative control failed: unprotected ActiveRect{} did not bleed across bars");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyCpuBitDepthScaling8And12)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyCpuBitDepthScaling8And12)
		{
			Plane Y10, Cb10, Cr10;
			BuildSyntheticScene(64, 48, 32, 24, Y10, Cb10, Cr10);
			auto scalePlane = [](const Plane& src, double s) {
				Plane o(src.w, src.h);
				for (size_t i = 0; i < src.v.size(); ++i) o.v[i] = src.v[i] * s;
				return o;
			};
			const auto r10 = SteadyChroma::Upsample(Y10, Cb10, Cr10, -0.5, 0.0, ActiveRect{}, 10);
			const auto r8 = SteadyChroma::Upsample(scalePlane(Y10, 0.25), scalePlane(Cb10, 0.25), scalePlane(Cr10, 0.25), -0.5, 0.0, ActiveRect{}, 8);
			const auto r12 = SteadyChroma::Upsample(scalePlane(Y10, 4.0), scalePlane(Cb10, 4.0), scalePlane(Cr10, 4.0), -0.5, 0.0, ActiveRect{}, 12);
			Assert::IsTrue(MaxAbsDiff(scalePlane(r8.cb, 4.0), r10.cb) < 1e-9);
			Assert::IsTrue(MaxAbsDiff(scalePlane(r8.cr, 4.0), r10.cr) < 1e-9);
			Assert::IsTrue(MaxAbsDiff(scalePlane(r12.cb, 0.25), r10.cb) < 1e-9);
			Assert::IsTrue(MaxAbsDiff(scalePlane(r12.cr, 0.25), r10.cr) < 1e-9);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyCpu444Passthrough)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyCpu444Passthrough)
		{
			Plane Y(32, 32, 500.0), Cb(32, 32, 400.0), Cr(32, 32, 600.0);
			const auto res = SteadyChroma::Upsample(Y, Cb, Cr, -0.5, 0.0);
			Assert::AreEqual(std::string("4:4:4: nothing to upsample"), res.status);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyCpuNegativeControlsAllFail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyCpuNegativeControlsAllFail)
		{
			const auto cases = LoadAllCases();
			double worstM0 = 0.0, worstM1 = 0.0, worstShift = 0.0, worstPull0 = 0.0, worstSelf = 0.0;
			for (const auto& vc : cases)
			{
				SteadyChroma::DebugOverrides m0; m0.forceMZero = true;
				const auto rM0 = SteadyChroma::Upsample(vc.Y, vc.Cb, vc.Cr, vc.shiftX(), vc.shiftY(), ActiveRect{}, 10, m0);
				worstM0 = (std::max)(worstM0, (std::max)(MaxAbsDiff(rM0.cb, vc.refCb), MaxAbsDiff(rM0.cr, vc.refCr)));

				SteadyChroma::DebugOverrides m1; m1.forceMOne = true;
				const auto rM1 = SteadyChroma::Upsample(vc.Y, vc.Cb, vc.Cr, vc.shiftX(), vc.shiftY(), ActiveRect{}, 10, m1);
				worstM1 = (std::max)(worstM1, (std::max)(MaxAbsDiff(rM1.cb, vc.refCb), MaxAbsDiff(rM1.cr, vc.refCr)));

				if (std::fabs(vc.sx) < 1e-6 && std::fabs(vc.sy - 0.5) < 1e-6)
				{
					const auto rSh = SteadyChroma::Upsample(vc.Y, vc.Cb, vc.Cr, 0.0, 0.0);
					worstShift = (std::max)(worstShift, (std::max)(MaxAbsDiff(rSh.cb, vc.refCb), MaxAbsDiff(rSh.cr, vc.refCr)));
				}

				SteadyChroma::DebugOverrides p0; p0.pull = 0.0;
				const auto rP0 = SteadyChroma::Upsample(vc.Y, vc.Cb, vc.Cr, vc.shiftX(), vc.shiftY(), ActiveRect{}, 10, p0);
				worstPull0 = (std::max)(worstPull0, (std::max)(MaxAbsDiff(rP0.cb, vc.refCb), MaxAbsDiff(rP0.cr, vc.refCr)));

                                // F3-06: Control #5 (SELF) is a fixture-separation sanity check using test-only SelfRef::Run
                                // (not a production regression control). Kept once in CPU tests only.
				const auto rSelf = SelfRef::Run(vc);
				worstSelf = (std::max)(worstSelf, (std::max)(MaxAbsDiff(rSelf.cb, vc.refCb), MaxAbsDiff(rSelf.cr, vc.refCr)));
			}
			char msg[256];
                        std::snprintf(msg, sizeof msg, "CPU negative controls worst max_err: M=0:%.3f M=1:%.3f left->centred:%.3f PULL=0:%.3f SELF(fixture-sanity):%.3f",
				worstM0, worstM1, worstShift, worstPull0, worstSelf);
			LogLine(msg);
			Assert::IsTrue(worstM0 > kParityToleranceCodes, L"Negative control M=0 must FAIL");
			Assert::IsTrue(worstM1 > kParityToleranceCodes, L"Negative control M=1 must FAIL");
			Assert::IsTrue(worstShift > kParityToleranceCodes, L"Negative control left->centred must FAIL");
			Assert::IsTrue(worstPull0 > kParityToleranceCodes, L"Negative control PULL=0 must FAIL");
                        Assert::IsTrue(worstSelf > kParityToleranceCodes, L"Fixture-separation sanity check SELF must FAIL");
                }

                // RED on a0abc2fb5 -> GREEN after F4-01 prod fix:
                // SteadyChroma::Upsample must reject unsupported subsampling (4:1:1, 4:4:0) with non-"ok" status.
                BEGIN_TEST_METHOD_ATTRIBUTE(SteadyCpuRejectsUnsupportedSubsampling)
                        TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
                END_TEST_METHOD_ATTRIBUTE()
                TEST_METHOD(SteadyCpuRejectsUnsupportedSubsampling)
                {
                        // 4:1:1 (fx=4, fy=1)
                        {
                                Plane Y(64, 32, 500.0), Cb(16, 32, 512.0), Cr(16, 32, 512.0);
                                const auto res = SteadyChroma::Upsample(Y, Cb, Cr, -0.5, 0.0, ActiveRect{}, 10);
                                Assert::AreNotEqual(std::string("ok"), res.status,
                                        L"4:1:1 subsampling must be rejected by STEADY (only 4:2:0 / 4:2:2 supported)");
                        }
                        // 4:4:0 (fx=1, fy=2)
                        {
                                Plane Y(32, 64, 500.0), Cb(32, 32, 512.0), Cr(32, 32, 512.0);
                                const auto res = SteadyChroma::Upsample(Y, Cb, Cr, -0.5, 0.0, ActiveRect{}, 10);
                                Assert::AreNotEqual(std::string("ok"), res.status,
                                        L"4:4:0 subsampling must be rejected by STEADY (only 4:2:0 / 4:2:2 supported)");
                        }
                }

                // RED on a0abc2fb5 -> GREEN after F4-02 prod fix:
                // Non-finite chroma (NaN/Inf) must map to neutral 512.0 (10-bit midpoint), NOT 0.0 (bright green).
                BEGIN_TEST_METHOD_ATTRIBUTE(SteadyCpuNonFiniteChromaStaysNeutral)
                        TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
                END_TEST_METHOD_ATTRIBUTE()
                TEST_METHOD(SteadyCpuNonFiniteChromaStaysNeutral)
                {
                        Plane Y(32, 32, 500.0), Cb(16, 16, 512.0), Cr(16, 16, 512.0);
                        const double qnan = std::numeric_limits<double>::quiet_NaN();
                        const double pinf = std::numeric_limits<double>::infinity();
                        Cb.at(8, 8) = qnan;
                        Cr.at(8, 8) = pinf;
                        const auto res = SteadyChroma::Upsample(Y, Cb, Cr, -0.5, 0.0, ActiveRect{}, 10);
                        Assert::AreEqual(std::string("ok"), res.status);
                        for (size_t i = 0; i < res.cb.v.size(); ++i)
                        {
                                Assert::IsTrue(std::isfinite(res.cb.v[i]), L"output Cb must stay finite");
                                Assert::IsTrue(std::isfinite(res.cr.v[i]), L"output Cr must stay finite");
                        }
                        Assert::IsTrue(std::fabs(res.cb.at(16, 16) - SteadyChroma::Spec::kMidCode10) < 1e-3,
                                L"NaN Cb must map to neutral 512.0, not 0.0");
                        Assert::IsTrue(std::fabs(res.cr.at(16, 16) - SteadyChroma::Spec::kMidCode10) < 1e-3,
                                L"Inf Cr must map to neutral 512.0, not 0.0");
		}
	};

	// =========================================================================
	// GPU Tests (WARP / hardware lane)
	// =========================================================================
	TEST_CLASS(SteadyChromaGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyGpuMatchesAllSixVectorsWithin01Code)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyGpuMatchesAllSixVectorsWithin01Code)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Failed to create libplacebo D3D11 device");
			const auto cases = LoadAllCases();
			SteadyChroma::Gpu::Module mod;
			ScopedModule modGuard(dev.Gpu(), mod);

			for (const auto& vc : cases)
			{
				ScopedTex tY(dev.Gpu(), UploadR16(dev.Gpu(), vc.Y));
				ScopedTex tC(dev.Gpu(), UploadRg16(dev.Gpu(), vc.Cb, vc.Cr));
				Assert::IsNotNull(tY.tex);
				Assert::IsNotNull(tC.tex);
				const bool isPq = vc.name.find("pq_") == 0;
				const pl_frame src = MakeFrame2(tY.tex, tC.tex, vc.shiftX(), vc.shiftY(), isPq);
				pl_frame out{};
				SteadyChroma::Gpu::Params params;
				params.colorDepth = 10;
				Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, src, params, out), Wide(mod.LastError()).c_str());
				Assert::AreEqual(5, mod.LastStats().passCount, L"Expected 5 compute passes");
				Assert::IsFalse(mod.LastStats().usedFloatIntermediates, L"UNORM inputs must use 16-bit integer intermediates, not float");
				Assert::AreEqual(2, out.num_planes, L"Output must be 2 planes (luma + full-size CbCr)");
				Assert::AreEqual(0.0f, out.planes[1].shift_x, L"Output shift_x must be 0 so libplacebo does not enlarge again");
				Assert::AreEqual(0.0f, out.planes[1].shift_y, L"Output shift_y must be 0 so libplacebo does not enlarge again");
				Assert::AreEqual(vc.Y.w, out.planes[1].texture->params.w);
				Assert::AreEqual(vc.Y.h, out.planes[1].texture->params.h);

				Plane gCb, gCr;
				Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), out.planes[1].texture, gCb, gCr));
				const double eCb = MaxAbsDiff(gCb, vc.refCb);
				const double eCr = MaxAbsDiff(gCr, vc.refCr);
				const double mx = (std::max)(eCb, eCr);
				char msg[160];
				std::snprintf(msg, sizeof msg, "GPU %s: max_err=%.6f (Cb=%.6f, Cr=%.6f)", vc.name.c_str(), mx, eCb, eCr);
				LogLine(msg);
				Assert::IsTrue(mx <= kParityToleranceCodes, Wide(msg).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyGpuThreePlaneMatchesTwoPlane)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyGpuThreePlaneMatchesTwoPlane)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create());
			const auto vc = LoadAllCases()[1]; // chart_left
			ScopedTex tY(dev.Gpu(), UploadR16(dev.Gpu(), vc.Y));
			ScopedTex tC(dev.Gpu(), UploadRg16(dev.Gpu(), vc.Cb, vc.Cr));
			ScopedTex tCb(dev.Gpu(), UploadR16(dev.Gpu(), vc.Cb));
			ScopedTex tCr(dev.Gpu(), UploadR16(dev.Gpu(), vc.Cr));
			SteadyChroma::Gpu::Module m2, m3;
			ScopedModule g2(dev.Gpu(), m2), g3(dev.Gpu(), m3);
			pl_frame o2{}, o3{};
			SteadyChroma::Gpu::Params p;
			Assert::IsTrue(m2.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, vc.shiftX(), vc.shiftY()), p, o2));
			Assert::IsTrue(m3.Apply(dev.Gpu(), dev.dispatch, MakeFrame3(tY.tex, tCb.tex, tCr.tex, vc.shiftX(), vc.shiftY()), p, o3));
			Plane b2, r2, b3, r3;
			Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), o2.planes[1].texture, b2, r2));
			Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), o3.planes[1].texture, b3, r3));
			Assert::AreEqual(0.0, MaxAbsDiff(b2, b3));
			Assert::AreEqual(0.0, MaxAbsDiff(r2, r3));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyGpuPreservesBtbAndWtwAndNoBarBleed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyGpuPreservesBtbAndWtwAndNoBarBleed)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create());
			Plane picY, picCb, picCr;
			BuildSyntheticScene(96, 64, 48, 32, picY, picCb, picCr);
			const int padL = 16, padT = 16, padR = 16, padB = 16;
			Plane Y(96 + padL + padR, 64 + padT + padB, 16.0);
			Plane Cb(48 + 16, 32 + 16, 16.0);
			Plane Cr(48 + 16, 32 + 16, 1000.0);
			for (int y = 0; y < 64; ++y)
				for (int x = 0; x < 96; ++x) Y.at(padL + x, padT + y) = picY.at(x, y);
			for (int y = 0; y < 32; ++y)
				for (int x = 0; x < 48; ++x) { Cb.at(8 + x, 8 + y) = picCb.at(x, y); Cr.at(8 + x, 8 + y) = picCr.at(x, y); }

			ScopedTex tY(dev.Gpu(), UploadR16(dev.Gpu(), Y));
			ScopedTex tC(dev.Gpu(), UploadRg16(dev.Gpu(), Cb, Cr));
			ScopedTex sY(dev.Gpu(), UploadR16(dev.Gpu(), picY));
			ScopedTex sC(dev.Gpu(), UploadRg16(dev.Gpu(), picCb, picCr));
			SteadyChroma::Gpu::Module mPad, mStd;
			ScopedModule gPad(dev.Gpu(), mPad), gStd(dev.Gpu(), mStd);
			SteadyChroma::Gpu::Params pPad, pStd;
			pPad.active = ActiveRect{ padL, padT, padL + 96, padT + 64 };
			pl_frame oPad{}, oStd{};
			Assert::IsTrue(mPad.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, -0.5, 0.0), pPad, oPad));
			Assert::IsTrue(mStd.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(sY.tex, sC.tex, -0.5, 0.0), pStd, oStd));
			Plane pb, pr, sb, sr;
			Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), oPad.planes[1].texture, pb, pr));
			Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), oStd.planes[1].texture, sb, sr));
			double maxAct = 0.0, maxBar = 0.0;
			for (int y = 0; y < Y.h; ++y)
				for (int x = 0; x < Y.w; ++x)
				{
					if (x >= pPad.active.left && x < pPad.active.right && y >= pPad.active.top && y < pPad.active.bottom)
					{
						maxAct = (std::max)(maxAct, std::fabs(pb.at(x, y) - sb.at(x - padL, y - padT)));
						maxAct = (std::max)(maxAct, std::fabs(pr.at(x, y) - sr.at(x - padL, y - padT)));
					}
					else
					{
						maxBar = (std::max)(maxBar, std::fabs(pb.at(x, y) - 16.0));
						maxBar = (std::max)(maxBar, std::fabs(pr.at(x, y) - 1000.0));
					}
				}
			Assert::IsTrue(maxAct <= 0.02, L"Bars bled into active picture on GPU");
			Assert::IsTrue(maxBar <= 0.02, L"Active picture bled into bars or BTB/WTW clipped on GPU");

			// Negative control (SUBAGENT-RULES §3): same bar-padded input with unprotected ActiveRect{} MUST bleed across the boundary.
			SteadyChroma::Gpu::Params pUnprot;
			pl_frame oUnprot{};
			Assert::IsTrue(mPad.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, -0.5, 0.0), pUnprot, oUnprot));
			Plane ub, ur;
			Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), oUnprot.planes[1].texture, ub, ur));
			double maxNegAct = 0.0, maxNegBar = 0.0;
			for (int y = 0; y < Y.h; ++y)
				for (int x = 0; x < Y.w; ++x)
				{
					if (x >= pPad.active.left && x < pPad.active.right && y >= pPad.active.top && y < pPad.active.bottom)
					{
						maxNegAct = (std::max)(maxNegAct, std::fabs(ub.at(x, y) - sb.at(x - padL, y - padT)));
						maxNegAct = (std::max)(maxNegAct, std::fabs(ur.at(x, y) - sr.at(x - padL, y - padT)));
					}
					else
					{
						maxNegBar = (std::max)(maxNegBar, std::fabs(ub.at(x, y) - 16.0));
						maxNegBar = (std::max)(maxNegBar, std::fabs(ur.at(x, y) - 1000.0));
					}
				}
			Assert::IsTrue(maxNegAct > 1.0 && maxNegBar > 1.0, L"GPU negative control failed: unprotected ActiveRect{} did not bleed across bars");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyGpuDefaultSitingFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyGpuDefaultSitingFallback)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create());
			const auto vc = LoadAllCases()[4]; // pq_topleft
			ScopedTex tY(dev.Gpu(), UploadR16(dev.Gpu(), vc.Y));
			ScopedTex tC(dev.Gpu(), UploadRg16(dev.Gpu(), vc.Cb, vc.Cr));
			SteadyChroma::Gpu::Module mod;
			ScopedModule g(dev.Gpu(), mod);
			SteadyChroma::Gpu::Params p;
			p.hasExplicitSiting = false;
			pl_frame out{};

			Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, 0.0, 0.0, false), p, out));
			Assert::AreEqual(-0.5, mod.LastStats().effectiveShiftX);
			Assert::AreEqual(0.0, mod.LastStats().effectiveShiftY);

			Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, 0.0, 0.0, true), p, out));
			Assert::AreEqual(-0.5, mod.LastStats().effectiveShiftX);
			Assert::AreEqual(-0.5, mod.LastStats().effectiveShiftY);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyGpuArenaMatchesPrivateTextures)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyGpuArenaMatchesPrivateTextures)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create());
			const auto vc = LoadAllCases()[1]; // chart_left
			ScopedTex tY(dev.Gpu(), UploadR16(dev.Gpu(), vc.Y));
			ScopedTex tC(dev.Gpu(), UploadRg16(dev.Gpu(), vc.Cb, vc.Cr));

			VpSkeleton::PlTexBackend backend(dev.Gpu());
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			const auto reqs = SteadyChroma::Gpu::Module::ArenaRequests(dev.Gpu(), vc.Y.w, vc.Y.h, vc.Cb.w, vc.Cb.h, false);
			Assert::IsFalse(reqs.empty());
			const VpSkeleton::ArenaPlan plan = VpSkeleton::PlanArena(reqs);
			Assert::IsTrue(arena.Reserve(plan));

			SteadyChroma::Gpu::Module mPriv, mArena;
			ScopedModule gPriv(dev.Gpu(), mPriv), gArena(dev.Gpu(), mArena);
			SteadyChroma::Gpu::Params pPriv, pArena;
			pArena.arena = &arena;
			pl_frame oPriv{}, oArena{};
			Assert::IsTrue(mPriv.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, vc.shiftX(), vc.shiftY()), pPriv, oPriv));
			Assert::IsTrue(mArena.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, vc.shiftX(), vc.shiftY()), pArena, oArena));
			Assert::IsTrue(mArena.LastStats().tempsInArena);
			Assert::IsFalse(mArena.ScratchShort());

			Plane b1, r1, b2, r2;
			Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), oPriv.planes[1].texture, b1, r1));
			Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), oArena.planes[1].texture, b2, r2));
			Assert::AreEqual(0.0, MaxAbsDiff(b1, b2));
			Assert::AreEqual(0.0, MaxAbsDiff(r1, r2));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyGpuNegativeControlsAllFail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyGpuNegativeControlsAllFail)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create());
			const auto cases = LoadAllCases();
			SteadyChroma::Gpu::Module mod;
			ScopedModule g(dev.Gpu(), mod);

                        double worstM0 = 0.0, worstM1 = 0.0, worstShift = 0.0, worstPull0 = 0.0;
			for (const auto& vc : cases)
			{
				ScopedTex tY(dev.Gpu(), UploadR16(dev.Gpu(), vc.Y));
				ScopedTex tC(dev.Gpu(), UploadRg16(dev.Gpu(), vc.Cb, vc.Cr));
				const bool isPq = vc.name.find("pq_") == 0;
				const pl_frame src = MakeFrame2(tY.tex, tC.tex, vc.shiftX(), vc.shiftY(), isPq);
				pl_frame out{};
				Plane b, r;

				SteadyChroma::Gpu::Params p; p.overrides.forceMZero = true;
				Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, src, p, out));
				Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), out.planes[1].texture, b, r));
				worstM0 = (std::max)(worstM0, (std::max)(MaxAbsDiff(b, vc.refCb), MaxAbsDiff(r, vc.refCr)));

				p = SteadyChroma::Gpu::Params{}; p.overrides.forceMOne = true;
				Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, src, p, out));
				Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), out.planes[1].texture, b, r));
				worstM1 = (std::max)(worstM1, (std::max)(MaxAbsDiff(b, vc.refCb), MaxAbsDiff(r, vc.refCr)));

				if (std::fabs(vc.sx) < 1e-6 && std::fabs(vc.sy - 0.5) < 1e-6)
				{
					p = SteadyChroma::Gpu::Params{};
					Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, 0.0, 0.0, isPq), p, out));
					Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), out.planes[1].texture, b, r));
					worstShift = (std::max)(worstShift, (std::max)(MaxAbsDiff(b, vc.refCb), MaxAbsDiff(r, vc.refCr)));
				}

				p = SteadyChroma::Gpu::Params{}; p.overrides.pull = 0.0;
				Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, src, p, out));
				Assert::IsTrue(DownloadRg16ToPlanes(dev.Gpu(), out.planes[1].texture, b, r));
				worstPull0 = (std::max)(worstPull0, (std::max)(MaxAbsDiff(b, vc.refCb), MaxAbsDiff(r, vc.refCr)));
			}
			char msg[256];
                        std::snprintf(msg, sizeof msg, "GPU negative controls worst max_err: M=0:%.3f M=1:%.3f left->centred:%.3f PULL=0:%.3f",
                                worstM0, worstM1, worstShift, worstPull0);
			LogLine(msg);
			Assert::IsTrue(worstM0 > kParityToleranceCodes);
			Assert::IsTrue(worstM1 > kParityToleranceCodes);
			Assert::IsTrue(worstShift > kParityToleranceCodes);
			Assert::IsTrue(worstPull0 > kParityToleranceCodes);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyGpu444PassthroughAndRejectsInvalid)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyGpu444PassthroughAndRejectsInvalid)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create());
			Plane Y(32, 32, 500.0), C(32, 32, 512.0);
			ScopedTex tY(dev.Gpu(), UploadR16(dev.Gpu(), Y));
			ScopedTex tC(dev.Gpu(), UploadRg16(dev.Gpu(), C, C));
			SteadyChroma::Gpu::Module mod;
			ScopedModule g(dev.Gpu(), mod);
			SteadyChroma::Gpu::Params p;
			pl_frame out{};

			Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, MakeFrame2(tY.tex, tC.tex, -0.5, 0.0), p, out));
			Assert::AreEqual(0, mod.LastStats().passCount);
			Assert::AreEqual(std::string("4:4:4: nothing to upsample"), mod.Status());

			pl_frame dv = MakeFrame2(tY.tex, tC.tex, -0.5, 0.0);
			dv.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			Assert::IsFalse(mod.Apply(dev.Gpu(), dev.dispatch, dv, p, out));
			Assert::IsTrue(mod.Failures() == 1);
			mod.Release(nullptr);
		}
	};

	// =========================================================================
	// Hardware Benchmark (RTX 3050 Ti / 1080p & 4K)
	// =========================================================================
	TEST_CLASS(SteadyChromaBenchTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SteadyGpuBench1080pAnd4K)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SteadyGpuBench1080pAnd4K)
		{
			std::string reason;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"SteadyGpuBench1080pAnd4K",
				HardwarePrerequisites::BenchOptedIn() && HardwarePrerequisites::HardwareD3D11Renderer(reason),
				reason.empty() ? "Bench opt-in not set" : reason))
				return;

			GpuDevice dev;
			Assert::IsTrue(dev.Create());
			const bool isWarp = dev.adapterName.find("Basic Render") != std::string::npos ||
				dev.adapterName.find("WARP") != std::string::npos;
			Assert::IsFalse(isWarp, L"Benchmark must run on hardware GPU, not WARP");

			MEMORYSTATUSEX mem{};
			mem.dwLength = sizeof(mem);
			GlobalMemoryStatusEx(&mem);
			char sysMsg[256];
			std::snprintf(sysMsg, sizeof sysMsg,
				"TELEMETRY: adapter='%s' cpu_threads=%u ram_load_pct=%lu ram_avail_gb=%.2f ram_total_gb=%.2f",
				dev.adapterName.c_str(),
				std::thread::hardware_concurrency(),
				static_cast<unsigned long>(mem.dwMemoryLoad),
				static_cast<double>(mem.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0),
				static_cast<double>(mem.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0));
			LogLine(sysMsg);

			auto bench = [&](int W, int H, const char* label) {
				const int cw = W / 2, ch = H / 2;
				Plane Y(W, H, 500.0), Cb(cw, ch, 512.0), Cr(cw, ch, 512.0);
				for (int y = 0; y < H; y += 2)
					for (int x = 0; x < W; x += 2)
						Y.at(x, y) = 420.0 + ((x ^ y) & 127);
				ScopedTex tY(dev.Gpu(), UploadR16(dev.Gpu(), Y));
				ScopedTex tC(dev.Gpu(), UploadRg16(dev.Gpu(), Cb, Cr));
				SteadyChroma::Gpu::Module mod;
				ScopedModule g(dev.Gpu(), mod);
				SteadyChroma::Gpu::Params p;
				const pl_frame src = MakeFrame2(tY.tex, tC.tex, -0.5, 0.0);
				pl_frame out{};

				for (int i = 0; i < 10; ++i)
				{
					Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, src, p, out));
					pl_gpu_finish(dev.Gpu());
				}
				std::vector<double> ms;
				ms.reserve(50);
				for (int i = 0; i < 50; ++i)
				{
					const auto t0 = std::chrono::steady_clock::now();
					Assert::IsTrue(mod.Apply(dev.Gpu(), dev.dispatch, src, p, out));
					pl_gpu_finish(dev.Gpu());
					const auto t1 = std::chrono::steady_clock::now();
					ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
				}
				std::sort(ms.begin(), ms.end());
				const double med = ms[ms.size() / 2];
				const double p95 = ms[(ms.size() * 95) / 100];
				const auto& st = mod.LastStats();
				char msg[256];
				std::snprintf(msg, sizeof msg,
					"BENCH %s (%dx%d 4:2:0 P010): passes=%d float_temps=%d out=%.2fMB temps=%.2fMB total=%.2fMB med=%.3fms p95=%.3fms min=%.3fms max=%.3fms",
					label, W, H, st.passCount, st.usedFloatIntermediates ? 1 : 0,
					static_cast<double>(st.outputBytes) / (1024.0 * 1024.0),
					static_cast<double>(st.tempBytes) / (1024.0 * 1024.0),
					static_cast<double>(st.outputBytes + st.tempBytes) / (1024.0 * 1024.0),
					med, p95, ms.front(), ms.back());
				LogLine(msg);
			};

			bench(1920, 1080, "1080p");
			bench(3840, 2160, "4K");
		}
	};
}
