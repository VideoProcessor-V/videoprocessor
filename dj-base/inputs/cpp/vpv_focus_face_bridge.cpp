// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// vpv_focus_face_bridge.cpp: Thin read-only CLI bridge compiling directly against UNCHANGED
// C:\dev\vp-train2-build\src\VP-V (commit 985feb71c) + FaceDetector.cpp (C++17, CPU-only,
// zero libplacebo / Qt / DirectML / GPU dependencies).
//
// Two CLI modes:
//   1. --self-check <runtime_dir> <model_path>
//      Verifies unchanged product FocusMap (RegionEvidence::ComputeFrame + BusyEdge::SobelMagnitude
//      + FocusMap::EdgeSums + FocusMap::ComputeGrid + FocusMap::Pack/Unpack) and FaceMask
//      (FaceMask::Detector with Backend::Cpu + BuildModelInput + Detect + Pack + View::Valid)
//      end-to-end in memory. Prints SELF_CHECK_OK on pass.
//   2. --run-batch <batch_tsv> <runtime_dir> <model_path>
//      Processes UTF-8/ASCII TSV rows (11 columns):
//        place_id\tstored_idx\tsrc_path\tbyte_offset\twidth\theight\tbits\tis_hdr\treset_prev\tout_focus_bin\tout_face_bin
//      using 64-bit file seeks (::_fseeki64) for >4 GiB HFR .yuv/.y4m files, exact bit-depth
//      conversion (10-bit verbatim, 8-bit << 2 = *4.0), and Backend::Cpu ORT EP.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <VP-V/modules/input/source_analysis/focus_map/FocusMap.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/input/source_analysis/regions/BusyEdge.h>
#include <VP-V/modules/input/source_analysis/face/FaceMask.h>
#include <VP-V/modules/input/source_analysis/face/FaceDetector.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	bool Utf8ToWide(const std::string& utf8, std::wstring& out)
	{
		out.clear();
		if (utf8.empty())
			return true;
		if (utf8.size() > static_cast<size_t>((std::numeric_limits<int>::max)()))
			return false;
		const int need = ::MultiByteToWideChar(
			CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
		if (need <= 0)
			return false;
		out.resize(static_cast<size_t>(need));
		const int got = ::MultiByteToWideChar(
			CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), &out[0], need);
		if (got != need)
		{
			out.clear();
			return false;
		}
		return true;
	}

	bool ParseInt64(const std::string& s, int64_t& out)
	{
		if (s.empty() ||
			std::isspace(static_cast<unsigned char>(s.front())) != 0 ||
			std::isspace(static_cast<unsigned char>(s.back())) != 0)
			return false;
		char* end = nullptr;
		errno = 0;
		const long long v = std::strtoll(s.c_str(), &end, 10);
		if (errno != 0 || end == nullptr || *end != '\0')
			return false;
		out = static_cast<int64_t>(v);
		return true;
	}

	bool ParseInt(const std::string& s, int& out)
	{
		int64_t v = 0;
		if (!ParseInt64(s, v))
			return false;
		if (v < (std::numeric_limits<int>::min)() || v > (std::numeric_limits<int>::max)())
			return false;
		out = static_cast<int>(v);
		return true;
	}

	std::vector<std::string> SplitTab(const std::string& line)
	{
		std::vector<std::string> cols;
		size_t start = 0;
		for (;;)
		{
			const size_t pos = line.find('\t', start);
			if (pos == std::string::npos)
			{
				cols.push_back(line.substr(start));
				break;
			}
			cols.push_back(line.substr(start, pos - start));
			start = pos + 1;
		}
		return cols;
	}

	bool WriteAllBytes(const std::string& pathUtf8, const uint8_t* data, size_t byteLen, std::string& err)
	{
		std::wstring wpath;
		if (!Utf8ToWide(pathUtf8, wpath))
		{
			err = "malformed UTF-8 output path: " + pathUtf8;
			return false;
		}
		const std::filesystem::path fspath(wpath);
		if (fspath.has_parent_path())
		{
			std::error_code ec;
			std::filesystem::create_directories(fspath.parent_path(), ec);
			if (ec)
			{
				err = "failed to create parent directory for '" + pathUtf8 + "': " + ec.message();
				return false;
			}
		}
		std::FILE* fp = ::_wfopen(wpath.c_str(), L"wb");
		if (!fp)
		{
			err = "cannot open output file for writing: " + pathUtf8;
			return false;
		}
		const size_t written = (byteLen > 0) ? std::fwrite(data, 1, byteLen, fp) : 0;
		const int closeRc = std::fclose(fp);
		if (written != byteLen || closeRc != 0)
		{
			err = "short write or close failure on '" + pathUtf8 + "' (wrote " +
				std::to_string(written) + " of " + std::to_string(byteLen) + " bytes)";
			return false;
		}
		return true;
	}

	struct CachedBinaryReader
	{
		std::string currentPath;
		std::FILE* fp = nullptr;

		~CachedBinaryReader() { Close(); }

		void Close()
		{
			if (fp)
			{
				std::fclose(fp);
				fp = nullptr;
			}
			currentPath.clear();
		}

		bool ReadLuma(const std::string& pathUtf8, int64_t byteOffset, int w, int h, int bits,
			std::vector<uint8_t>& buf8, std::vector<uint16_t>& buf16, std::string& err)
		{
			if (w <= 0 || h <= 0)
			{
				err = "non-positive frame dimensions";
				return false;
			}
			if (bits != 8 && bits != 10)
			{
				err = "unsupported bit depth " + std::to_string(bits) + " (expected 8 or 10)";
				return false;
			}
			if (byteOffset < 0)
			{
				err = "negative byte_offset " + std::to_string(byteOffset);
				return false;
			}
			if (!fp || currentPath != pathUtf8)
			{
				Close();
				std::wstring wsrc;
				if (!Utf8ToWide(pathUtf8, wsrc))
				{
					err = "malformed UTF-8 source path: " + pathUtf8;
					return false;
				}
				fp = ::_wfopen(wsrc.c_str(), L"rb");
				if (!fp)
				{
					err = "cannot open source file: " + pathUtf8;
					return false;
				}
				currentPath = pathUtf8;
			}
			if (::_fseeki64(fp, static_cast<__int64>(byteOffset), SEEK_SET) != 0)
			{
				err = "64-bit seek failed at byte_offset=" + std::to_string(byteOffset) + " in " + pathUtf8;
				return false;
			}
			const size_t nPixels = static_cast<size_t>(w) * static_cast<size_t>(h);
			if (bits == 8)
			{
				buf8.resize(nPixels);
				const size_t got = std::fread(buf8.data(), sizeof(uint8_t), nPixels, fp);
				if (got != nPixels)
				{
					err = "short 8-bit luma read in " + pathUtf8 + " at offset " + std::to_string(byteOffset) +
						" (got " + std::to_string(got) + " of " + std::to_string(nPixels) + " samples)";
					return false;
				}
			}
			else
			{
				buf16.resize(nPixels);
				const size_t got = std::fread(buf16.data(), sizeof(uint16_t), nPixels, fp);
				if (got != nPixels)
				{
					err = "short 10-bit luma read in " + pathUtf8 + " at offset " + std::to_string(byteOffset) +
						" (got " + std::to_string(got) + " of " + std::to_string(nPixels) + " samples)";
					return false;
				}
				for (size_t i = 0; i < nPixels; ++i)
				{
					if (buf16[i] > 1023u)
					{
						err = "10-bit luma sample out of range (>1023) in " + pathUtf8 +
							" at offset " + std::to_string(byteOffset) +
							", pixel " + std::to_string(i) + ": value=" + std::to_string(buf16[i]);
						return false;
					}
				}
			}
			return true;
		}
	};

	struct BatchRow
	{
		std::string placeId;
		int64_t storedIdx = 0;
		std::string srcPath;
		int64_t byteOffset = 0;
		int width = 0;
		int height = 0;
		int bits = 0;
		bool isHdr = false;
		bool resetPrev = false;
		std::string outFocusBin;
		std::string outFaceBin;
	};

	int RunSelfCheck(const std::string& runtimeDir, const std::string& modelPath)
	{
		// Part 1A: Small 256x128 (B=8) end-to-end product pipeline check (sharp step + flat zero-confidence
		// + FocusMap::Pack/Unpack round-trip).
		{
			const int w = 256, h = 128;
			const size_t nPx = static_cast<size_t>(w) * static_cast<size_t>(h);
			GrainSplit::Plane luma10(w, h, 400.0);
			std::vector<float> lumaF(nPx, 400.0f);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					// Sharp 1-px step at x=60 (center of block bx=7 [56..63]), 24-px linear ramp at x=180..204
					double v = 400.0;
					if (x >= 60 && x < 180)
						v = 600.0;
					else if (x >= 180 && x < 204)
						v = 600.0 - 200.0 * static_cast<double>(x - 180) / 24.0;
					luma10.at(x, y) = v;
					lumaF[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = static_cast<float>(v);
				}
			}

			RegionEvidence::Externals ex;
			ex.transfer = static_cast<int>(RegionEvidence::Transfer::SdrGamma);
			const RegionEvidence::Precursors p11 = RegionEvidence::ComputeFrame(luma10, ex);
			const FocusMap::Geometry g = FocusMap::Geometry::Make(w, h);
			if (!p11.Valid() || g.block != 8 || g.gw != 32 || g.gh != 16 ||
				p11.data.size() != g.Blocks() * static_cast<size_t>(RegionEvidence::kPrecursorChannels))
			{
				std::fprintf(stderr, "self-check FAILED: invalid 256x128 P11 precursors or geometry\n");
				return 1;
			}
			std::vector<float> p11F(p11.data.size());
			for (size_t i = 0; i < p11.data.size(); ++i)
				p11F[i] = static_cast<float>(p11.data[i]);

			const std::vector<float> sobel = RegionEvidence::BusyEdge::SobelMagnitude(lumaF.data(), w, h);
			std::vector<float> sum2, sum4;
			FocusMap::EdgeSums(g, reinterpret_cast<const uint8_t*>(sobel.data()), sum2, sum4);
			FocusMap::EdgeInput edgeIn;
			edgeIn.sum2 = sum2.data();
			edgeIn.sum4 = sum4.data();

			std::vector<FocusMap::Block> blocks;
			FocusMap::ComputeGrid(FocusMap::Params{}, g, p11F.data(), nullptr, nullptr, nullptr, false, blocks, edgeIn, FocusMap::EdgeInput{});

			std::vector<uint8_t> packed(g.Blocks() * static_cast<size_t>(FocusMap::kBytesPerBlock), 0);
			for (size_t i = 0; i < blocks.size(); ++i)
				FocusMap::Pack(blocks[i], packed.data() + i * static_cast<size_t>(FocusMap::kBytesPerBlock));

			// Verify sharp step block (bx=7, by=8) and flat block (bx=0, by=8) through Pack/Unpack.
			const size_t sharpIdx = static_cast<size_t>(8) * static_cast<size_t>(g.gw) + static_cast<size_t>(7);
			const size_t flatIdx = static_cast<size_t>(8) * static_cast<size_t>(g.gw) + static_cast<size_t>(0);
			const FocusMap::Block sharpB = FocusMap::Unpack(packed.data() + sharpIdx * static_cast<size_t>(FocusMap::kBytesPerBlock));
			const FocusMap::Block flatB = FocusMap::Unpack(packed.data() + flatIdx * static_cast<size_t>(FocusMap::kBytesPerBlock));
			if ((sharpB.flags & FocusMap::kValid) == 0 || !(sharpB.defocus < 0.2f) || !(sharpB.confidence > 0.5f))
			{
				std::fprintf(stderr, "self-check FAILED: 256x128 sharp step block unexpected (defocus=%.4f conf=%.4f flags=%u)\n",
					sharpB.defocus, sharpB.confidence, static_cast<unsigned>(sharpB.flags));
				return 1;
			}
			if ((flatB.flags & FocusMap::kValid) == 0 || !(flatB.confidence < 0.01f))
			{
				std::fprintf(stderr, "self-check FAILED: 256x128 flat block expected ~0 confidence (conf=%.4f flags=%u)\n",
					flatB.confidence, static_cast<unsigned>(flatB.flags));
				return 1;
			}
			if (std::fabs(sharpB.defocus - blocks[sharpIdx].defocus) > 2e-5f ||
				std::fabs(sharpB.confidence - blocks[sharpIdx].confidence) > 2e-5f ||
				sharpB.flags != blocks[sharpIdx].flags)
			{
				std::fprintf(stderr, "self-check FAILED: FocusMap Pack/Unpack round-trip drift\n");
				return 1;
			}
		}

		// Part 1B: Sharp-vs-defocused separation check through the exact unchanged product pipeline
		// at 4K-scale block size (H=1536 -> BlockSizeFor(1536)=32, sigmaLow=12 px, gw=8, gh=48).
		// Note: at H=128 (B=8, sigmaLow=3 px), unchanged FocusMap.h v2 (edgeLo=0.05, edgeHi=0.6)
		// has ratio >= 0.89 > edgeHi on smooth noise-free ramps; at B=32 (4K scale), a smooth 64-px
		// 2D wave falls squarely inside the v2 defocused range (ratio ~= 0.06..0.10 -> defocus ~= 0.91..0.99).
		{
			const int w = 256, h = 1536;
			const size_t nPx = static_cast<size_t>(w) * static_cast<size_t>(h);
			constexpr double kTwoPi = 6.283185307179586476925286766559;
			GrainSplit::Plane luma10(w, h, 400.0);
			std::vector<float> lumaF(nPx, 400.0f);
			for (int y = 0; y < h; ++y)
			{
				const double sy = std::sin(kTwoPi * static_cast<double>(y) / 64.0);
				for (int x = 0; x < w; ++x)
				{
					double v = 400.0;
					if (x >= 48 && x < 128)
						v = 600.0;
					else if (x >= 128)
						v = 500.0 + 100.0 * std::sin(kTwoPi * static_cast<double>(x - 128) / 64.0) * sy;
					luma10.at(x, y) = v;
					lumaF[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = static_cast<float>(v);
				}
			}

			RegionEvidence::Externals ex;
			ex.transfer = static_cast<int>(RegionEvidence::Transfer::SdrGamma);
			const RegionEvidence::Precursors p11 = RegionEvidence::ComputeFrame(luma10, ex);
			const FocusMap::Geometry g = FocusMap::Geometry::Make(w, h);
			if (!p11.Valid() || g.block != 32 || g.gw != 8 || g.gh != 48)
			{
				std::fprintf(stderr, "self-check FAILED: invalid 256x1536 P11 precursors or geometry\n");
				return 1;
			}
			std::vector<float> p11F(p11.data.size());
			for (size_t i = 0; i < p11.data.size(); ++i)
				p11F[i] = static_cast<float>(p11.data[i]);

			const std::vector<float> sobel = RegionEvidence::BusyEdge::SobelMagnitude(lumaF.data(), w, h);
			std::vector<float> sum2, sum4;
			FocusMap::EdgeSums(g, reinterpret_cast<const uint8_t*>(sobel.data()), sum2, sum4);
			FocusMap::EdgeInput edgeIn;
			edgeIn.sum2 = sum2.data();
			edgeIn.sum4 = sum4.data();

			std::vector<FocusMap::Block> blocks;
			FocusMap::ComputeGrid(FocusMap::Params{}, g, p11F.data(), nullptr, nullptr, nullptr, false, blocks, edgeIn, FocusMap::EdgeInput{});

			std::vector<uint8_t> packed(g.Blocks() * static_cast<size_t>(FocusMap::kBytesPerBlock), 0);
			for (size_t i = 0; i < blocks.size(); ++i)
				FocusMap::Pack(blocks[i], packed.data() + i * static_cast<size_t>(FocusMap::kBytesPerBlock));

			const size_t sharpIdx = static_cast<size_t>(24) * static_cast<size_t>(g.gw) + static_cast<size_t>(1);
			const size_t softIdx = static_cast<size_t>(24) * static_cast<size_t>(g.gw) + static_cast<size_t>(5);
			const FocusMap::Block sharpB = FocusMap::Unpack(packed.data() + sharpIdx * static_cast<size_t>(FocusMap::kBytesPerBlock));
			const FocusMap::Block softB = FocusMap::Unpack(packed.data() + softIdx * static_cast<size_t>(FocusMap::kBytesPerBlock));
			if ((sharpB.flags & FocusMap::kValid) == 0 || !(sharpB.defocus < 0.2f) || !(sharpB.confidence > 0.5f))
			{
				std::fprintf(stderr, "self-check FAILED: 256x1536 sharp block failed (defocus=%.4f conf=%.4f flags=%u)\n",
					sharpB.defocus, sharpB.confidence, static_cast<unsigned>(sharpB.flags));
				return 1;
			}
			if ((softB.flags & FocusMap::kValid) == 0 || !(softB.defocus > 0.7f) || !(softB.confidence > 0.5f))
			{
				std::fprintf(stderr, "self-check FAILED: 256x1536 defocused block failed (defocus=%.4f conf=%.4f flags=%u)\n",
					softB.defocus, softB.confidence, static_cast<unsigned>(softB.flags));
				return 1;
			}
		}

		// Part 2: FaceMask::Detector (Backend::Cpu) on uniform 192x128 10-bit studio gray frame (512 codes).
		{
			FaceMask::DetectorConfig cfg;
			if (!Utf8ToWide(runtimeDir, cfg.runtimeDir) || !Utf8ToWide(modelPath, cfg.modelPath))
			{
				std::fprintf(stderr, "self-check FAILED: malformed UTF-8 in runtime_dir or model_path\n");
				return 1;
			}
			cfg.backend = FaceMask::Backend::Cpu;
			cfg.maxModelWidth = 640;
			cfg.decode = FaceMask::DecodeParams{};

			FaceMask::Detector det;
			if (!det.Open(cfg))
			{
				std::fprintf(stderr, "self-check FAILED: FaceMask::Detector::Open(Cpu) failed [%s]: %s\n",
					FaceMask::Token(det.State()), det.LastError().c_str());
				return 1;
			}

			const int fw = 192, fh = 128;
			std::vector<uint16_t> gray10(static_cast<size_t>(fw) * static_cast<size_t>(fh), uint16_t(512));
			VpSkeleton::SourceFrameView view{};
			view.seq = 0;
			view.luma = gray10.data();
			view.width = static_cast<uint32_t>(fw);
			view.height = static_cast<uint32_t>(fh);
			view.strideSamples = static_cast<uint32_t>(fw);
			view.sourceBits = 10;
			view.msbShift = 6;

			FaceMask::ModelInput modelIn;
			if (!FaceMask::BuildModelInput(view, cfg.maxModelWidth, modelIn))
			{
				std::fprintf(stderr, "self-check FAILED: FaceMask::BuildModelInput returned false\n");
				return 1;
			}

			std::vector<FaceMask::Box> faces;
			bool truncated = false;
			if (!det.Detect(modelIn, fw, fh, faces, &truncated))
			{
				std::fprintf(stderr, "self-check FAILED: FaceMask::Detector::Detect failed [%s]: %s\n",
					FaceMask::Token(det.State()), det.LastError().c_str());
				return 1;
			}

			FaceMask::Grid fgrid;
			fgrid.width = fw;
			fgrid.height = fh;
			std::vector<uint8_t> faceBytes;
			const uint8_t fflags = static_cast<uint8_t>(FaceMask::kDetectorRan | (truncated ? FaceMask::kTruncated : 0u));
			FaceMask::Pack(fgrid, faces, fflags, faceBytes);

			FaceMask::View fview;
			fview.data = faceBytes.data();
			fview.bytes = faceBytes.size();
			fview.grid = fgrid;
			if (!fview.Valid() || !fview.DetectorRan() || fview.FaceCount() != 0)
			{
				std::fprintf(stderr, "self-check FAILED: FaceMask::View check failed (valid=%d ran=%d faces=%d)\n",
					fview.Valid() ? 1 : 0, fview.DetectorRan() ? 1 : 0, fview.FaceCount());
				return 1;
			}
		}

		std::printf("SELF_CHECK_OK\n");
		std::fflush(stdout);
		return 0;
	}

	int RunBatch(const std::string& batchTsvPath, const std::string& runtimeDir, const std::string& modelPath)
	{
		std::wstring wTsvPath, wRuntimeDir, wModelPath;
		if (!Utf8ToWide(batchTsvPath, wTsvPath) || !Utf8ToWide(runtimeDir, wRuntimeDir) || !Utf8ToWide(modelPath, wModelPath))
		{
			std::fprintf(stderr, "vpv_focus_face_bridge: malformed UTF-8 in CLI path argument\n");
			return 2;
		}
		const std::filesystem::path tsvFsPath(wTsvPath);
		std::ifstream ifs(tsvFsPath);
		if (!ifs.is_open())
		{
			std::fprintf(stderr, "vpv_focus_face_bridge: cannot open batch TSV: %s\n", batchTsvPath.c_str());
			return 2;
		}

		std::vector<BatchRow> rows;
		bool anyFaceRequested = false;
		std::string line;
		size_t lineNo = 0;
		while (std::getline(ifs, line))
		{
			++lineNo;
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			if (line.empty() || line[0] == '#')
				continue;

			const std::vector<std::string> cols = SplitTab(line);
			if (cols.size() != 11)
			{
				std::fprintf(stderr, "vpv_focus_face_bridge: TSV line %zu has %zu columns (expected 11)\n",
					lineNo, cols.size());
				return 2;
			}

			BatchRow r;
			r.placeId = cols[0];
			r.srcPath = cols[2];
			r.outFocusBin = cols[9];
			r.outFaceBin = cols[10];
			int hdrInt = 0, resetInt = 0;
			if (!ParseInt64(cols[1], r.storedIdx) ||
				!ParseInt64(cols[3], r.byteOffset) ||
				!ParseInt(cols[4], r.width) ||
				!ParseInt(cols[5], r.height) ||
				!ParseInt(cols[6], r.bits) ||
				!ParseInt(cols[7], hdrInt) ||
				!ParseInt(cols[8], resetInt))
			{
				std::fprintf(stderr, "vpv_focus_face_bridge: invalid numeric field on TSV line %zu\n", lineNo);
				return 2;
			}
			if (r.storedIdx < 0 || r.width <= 0 || r.height <= 0 || (r.bits != 8 && r.bits != 10) ||
				r.byteOffset < 0 || (hdrInt != 0 && hdrInt != 1) || (resetInt != 0 && resetInt != 1))
			{
				std::fprintf(stderr, "vpv_focus_face_bridge: out-of-contract parameters on TSV line %zu (stored_idx=%lld w=%d h=%d bits=%d off=%lld)\n",
					lineNo, static_cast<long long>(r.storedIdx), r.width, r.height, r.bits, static_cast<long long>(r.byteOffset));
				return 2;
			}
			r.isHdr = (hdrInt != 0);
			r.resetPrev = (resetInt != 0);
			if (r.outFaceBin != "-")
				anyFaceRequested = true;
			rows.push_back(std::move(r));
		}
		if (ifs.bad())
		{
			std::fprintf(stderr, "vpv_focus_face_bridge: I/O error while reading batch TSV: %s\n", batchTsvPath.c_str());
			return 2;
		}

		FaceMask::Detector det;
		FaceMask::DetectorConfig detCfg;
		detCfg.runtimeDir = wRuntimeDir;
		detCfg.modelPath = wModelPath;
		detCfg.backend = FaceMask::Backend::Cpu;
		detCfg.maxModelWidth = 640;
		detCfg.decode = FaceMask::DecodeParams{};

		if (anyFaceRequested)
		{
			if (!det.Open(detCfg))
			{
				std::fprintf(stderr, "vpv_focus_face_bridge: FaceMask::Detector::Open(Cpu) failed [%s]: %s\n",
					FaceMask::Token(det.State()), det.LastError().c_str());
				return 2;
			}
		}

		CachedBinaryReader reader;
		std::vector<uint8_t> buf8;
		std::vector<uint16_t> buf16;
		std::vector<uint16_t> rawU16;
		std::vector<float> lumaFloat10;

		std::vector<float> prevP11F;
		std::vector<float> prevSum2;
		std::vector<float> prevSum4;
		int prevW = 0, prevH = 0;
		bool havePrev = false;

		for (size_t ri = 0; ri < rows.size(); ++ri)
		{
			const BatchRow& row = rows[ri];
			const int w = row.width;
			const int h = row.height;
			const int bits = row.bits;
			const bool wantFocus = (row.outFocusBin != "-");
			const bool wantFace = (row.outFaceBin != "-");

			if (row.resetPrev || !havePrev || prevW != w || prevH != h)
			{
				havePrev = false;
				prevP11F.clear();
				prevSum2.clear();
				prevSum4.clear();
				prevW = 0;
				prevH = 0;
			}

			std::string ioErr;
			if (!reader.ReadLuma(row.srcPath, row.byteOffset, w, h, bits, buf8, buf16, ioErr))
			{
				std::fprintf(stderr, "vpv_focus_face_bridge: row %zu (%s#%lld) read failed: %s\n",
					ri, row.placeId.c_str(), static_cast<long long>(row.storedIdx), ioErr.c_str());
				return 2;
			}

			const size_t nPx = static_cast<size_t>(w) * static_cast<size_t>(h);
			const FocusMap::Geometry g = FocusMap::Geometry::Make(w, h);
			size_t validBlocks = 0;
			double meanDefocus = 0.0;
			double meanConf = 0.0;
			double focusMs = 0.0;

			if (wantFocus)
			{
				const auto t0 = std::chrono::steady_clock::now();

				GrainSplit::Plane lumaPlane10(w, h, 0.0);
				lumaFloat10.resize(nPx);
				if (bits == 10)
				{
					for (size_t i = 0; i < nPx; ++i)
					{
						const uint16_t s = buf16[i];
						lumaPlane10.v[i] = static_cast<double>(s);
						lumaFloat10[i] = static_cast<float>(s);
					}
				}
				else
				{
					// Exact bit-depth law: 8-bit << 2 (* 4.0), matching EdgeMapFill.h:164 & P11CropFill.h:419.
					for (size_t i = 0; i < nPx; ++i)
					{
						const uint32_t s10 = static_cast<uint32_t>(buf8[i]) << 2;
						lumaPlane10.v[i] = static_cast<double>(s10);
						lumaFloat10[i] = static_cast<float>(s10);
					}
				}

				RegionEvidence::Externals ex;
				ex.transfer = row.isHdr
					? static_cast<int>(RegionEvidence::Transfer::Pq)
					: static_cast<int>(RegionEvidence::Transfer::SdrGamma);
				const RegionEvidence::Precursors curP11 = RegionEvidence::ComputeFrame(lumaPlane10, ex);
				const size_t expectedP11Floats = g.Blocks() * static_cast<size_t>(RegionEvidence::kPrecursorChannels);
				if (!curP11.Valid() || curP11.data.size() != expectedP11Floats)
				{
					std::fprintf(stderr, "vpv_focus_face_bridge: RegionEvidence::ComputeFrame invalid on %s#%lld\n",
						row.placeId.c_str(), static_cast<long long>(row.storedIdx));
					return 2;
				}
				std::vector<float> curP11F(expectedP11Floats);
				for (size_t i = 0; i < expectedP11Floats; ++i)
					curP11F[i] = static_cast<float>(curP11.data[i]);

				const std::vector<float> sobel = RegionEvidence::BusyEdge::SobelMagnitude(lumaFloat10.data(), w, h);
				std::vector<float> sum2, sum4;
				FocusMap::EdgeSums(g, reinterpret_cast<const uint8_t*>(sobel.data()), sum2, sum4);

				FocusMap::EdgeInput edgeIn;
				edgeIn.sum2 = sum2.data();
				edgeIn.sum4 = sum4.data();
				FocusMap::EdgeInput prevEdgeIn;
				if (havePrev)
				{
					prevEdgeIn.sum2 = prevSum2.data();
					prevEdgeIn.sum4 = prevSum4.data();
				}

				std::vector<FocusMap::Block> blocks;
				FocusMap::ComputeGrid(
					FocusMap::Params{},
					g,
					curP11F.data(),
					havePrev ? prevP11F.data() : nullptr,
					nullptr,
					nullptr,
					false,
					blocks,
					edgeIn,
					prevEdgeIn);

				std::vector<uint8_t> outBytes(g.Blocks() * static_cast<size_t>(FocusMap::kBytesPerBlock), 0);
				double sumDef = 0.0, sumConf = 0.0;
				for (size_t i = 0; i < blocks.size(); ++i)
				{
					FocusMap::Pack(blocks[i], outBytes.data() + i * static_cast<size_t>(FocusMap::kBytesPerBlock));
					if ((blocks[i].flags & FocusMap::kValid) != 0)
					{
						++validBlocks;
						sumDef += static_cast<double>(blocks[i].defocus);
						sumConf += static_cast<double>(blocks[i].confidence);
					}
				}
				if (validBlocks > 0)
				{
					meanDefocus = sumDef / static_cast<double>(validBlocks);
					meanConf = sumConf / static_cast<double>(validBlocks);
				}

				std::string writeErr;
				if (!WriteAllBytes(row.outFocusBin, outBytes.data(), outBytes.size(), writeErr))
				{
					std::fprintf(stderr, "vpv_focus_face_bridge: %s\n", writeErr.c_str());
					return 2;
				}

				prevP11F = std::move(curP11F);
				prevSum2 = std::move(sum2);
				prevSum4 = std::move(sum4);
				prevW = w;
				prevH = h;
				havePrev = true;

				const auto t1 = std::chrono::steady_clock::now();
				focusMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
			}
			else
			{
				havePrev = false;
				prevP11F.clear();
				prevSum2.clear();
				prevSum4.clear();
				prevW = 0;
				prevH = 0;
			}

			size_t faceCount = 0;
			float topFaceScore = 0.0f;
			double faceMs = 0.0;

			if (wantFace)
			{
				const auto t0 = std::chrono::steady_clock::now();

				rawU16.resize(nPx);
				if (bits == 10)
				{
					std::memcpy(rawU16.data(), buf16.data(), nPx * sizeof(uint16_t));
				}
				else
				{
					for (size_t i = 0; i < nPx; ++i)
						rawU16[i] = static_cast<uint16_t>(buf8[i]);
				}

				VpSkeleton::SourceFrameView view{};
				view.seq = static_cast<uint64_t>(row.storedIdx);
				view.luma = rawU16.data();
				view.width = static_cast<uint32_t>(w);
				view.height = static_cast<uint32_t>(h);
				view.strideSamples = static_cast<uint32_t>(w);
				view.sourceBits = static_cast<uint8_t>(bits);
				view.msbShift = static_cast<uint8_t>(16 - bits);

				FaceMask::Grid fgrid;
				fgrid.width = w;
				fgrid.height = h;
				if (!fgrid.Valid())
				{
					std::fprintf(stderr, "vpv_focus_face_bridge: FaceMask::Grid invalid for %dx%d on %s#%lld\n",
						w, h, row.placeId.c_str(), static_cast<long long>(row.storedIdx));
					return 2;
				}

				FaceMask::ModelInput modelIn;
				if (!FaceMask::BuildModelInput(view, detCfg.maxModelWidth, modelIn))
				{
					std::fprintf(stderr, "vpv_focus_face_bridge: FaceMask::BuildModelInput failed on %s#%lld\n",
						row.placeId.c_str(), static_cast<long long>(row.storedIdx));
					return 2;
				}

				std::vector<FaceMask::Box> faces;
				bool truncated = false;
				if (!det.Detect(modelIn, w, h, faces, &truncated))
				{
					std::fprintf(stderr, "vpv_focus_face_bridge: FaceMask::Detector::Detect failed on %s#%lld [%s]: %s\n",
						row.placeId.c_str(), static_cast<long long>(row.storedIdx),
						FaceMask::Token(det.State()), det.LastError().c_str());
					return 2;
				}

				std::vector<uint8_t> faceBytes;
				const uint8_t fflags = static_cast<uint8_t>(FaceMask::kDetectorRan | (truncated ? FaceMask::kTruncated : 0u));
				FaceMask::Pack(fgrid, faces, fflags, faceBytes);

				FaceMask::View fview;
				fview.data = faceBytes.data();
				fview.bytes = faceBytes.size();
				fview.grid = fgrid;
				if (!fview.Valid())
				{
					std::fprintf(stderr, "vpv_focus_face_bridge: packed FaceMask::View invalid on %s#%lld\n",
						row.placeId.c_str(), static_cast<long long>(row.storedIdx));
					return 2;
				}

				std::string writeErr;
				if (!WriteAllBytes(row.outFaceBin, faceBytes.data(), faceBytes.size(), writeErr))
				{
					std::fprintf(stderr, "vpv_focus_face_bridge: %s\n", writeErr.c_str());
					return 2;
				}

				faceCount = static_cast<size_t>(fview.FaceCount());
				for (size_t fi = 0; fi < faceCount; ++fi)
				{
					const float sc = fview.FaceAt(static_cast<int>(fi)).score;
					if (sc > topFaceScore)
						topFaceScore = sc;
				}

				const auto t1 = std::chrono::steady_clock::now();
				faceMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
			}

			std::printf("OK\t%s\t%lld\t%d\t%d\t%d\t%d\t%d\t%zu\t%.6f\t%.6f\t%zu\t%.6f\t%.3f\t%.3f\n",
				row.placeId.c_str(),
				static_cast<long long>(row.storedIdx),
				w, h, g.block, g.gw, g.gh,
				validBlocks, meanDefocus, meanConf,
				faceCount, static_cast<double>(topFaceScore),
				focusMs, faceMs);
			std::fflush(stdout);
		}

		return 0;
	}
}

int main(int argc, char** argv)
{
	if (argc == 4 && std::strcmp(argv[1], "--self-check") == 0)
		return RunSelfCheck(argv[2], argv[3]);
	if (argc == 5 && std::strcmp(argv[1], "--run-batch") == 0)
		return RunBatch(argv[2], argv[3], argv[4]);

	std::fprintf(stderr,
		"usage:\n"
		"  vpv_focus_face_bridge --self-check <runtime_dir> <model_path>\n"
		"  vpv_focus_face_bridge --run-batch <batch_tsv> <runtime_dir> <model_path>\n");
	return 2;
}
