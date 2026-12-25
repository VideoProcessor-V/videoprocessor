// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail Host Product Readers, Cell-Grid Remappers, Camera Resolver, and Bridge Unpack/Repack Shaders.
#include <VP-V/modules/repair/temporal_detail/host/TdHostInternal.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraUsable.h>

namespace TdV2
{
	namespace
	{
		// Rejects any recovered candidate smaller than (hintW, hintH) so truncated or smaller mismatched payloads fail closed.
		bool ResolveFaceGrid(const std::vector<uint8_t>& faceBytes, int exactW, int exactH, int hintW, int hintH,
			FaceMask::Grid& outGrid)
		{
			if (exactW > 0 && exactH > 0)
			{
				FaceMask::View exact;
				exact.data = faceBytes.data();
				exact.bytes = faceBytes.size();
				exact.grid.width = exactW;
				exact.grid.height = exactH;
				outGrid = exact.grid;
				return exact.Valid();
			}
			if (hintW > 0 && hintH > 0)
			{
				FaceMask::View direct;
				direct.data = faceBytes.data();
				direct.bytes = faceBytes.size();
				direct.grid.width = hintW;
				direct.grid.height = hintH;
				if (direct.Valid())
				{
					outGrid = direct.grid;
					return true;
				}
			}
			if (faceBytes.size() < FaceMask::kFixedBytes)
			{
				outGrid.width = hintW;
				outGrid.height = hintH;
				return false;
			}
			const uint8_t* p = faceBytes.data();
			const int cellsW = int(FaceMask::Get16(p + 8));
			const int cellsH = int(FaceMask::Get16(p + 10));
			if (FaceMask::Get32(p) == FaceMask::kMagic && FaceMask::Get16(p + 4) == FaceMask::kVersion
				&& p[6] == FaceMask::kCellPx && FaceMask::Get16(p + 12) <= FaceMask::kMaxFaces
				&& cellsW > 0 && cellsH > 0)
			{
				const size_t cellsBytes = size_t(cellsW) * size_t(cellsH);
				if (faceBytes.size() >= FaceMask::kFixedBytes + cellsBytes)
				{
					const size_t softBytes = faceBytes.size() - FaceMask::kFixedBytes - cellsBytes;
					for (int dw = 0; dw < 4; ++dw)
					{
						const int sw = cellsW * 4 - dw;
						if (sw <= 0 || (softBytes % size_t(sw)) != 0u)
							continue;
						const size_t sh = softBytes / size_t(sw);
						if (sh == 0u || sh > size_t(cellsH * 4))
							continue;
						const int dh = cellsH * 4 - int(sh);
						if (dh < 0 || dh >= 4)
							continue;
						const int candW = sw * FaceMask::kSoftPx;
						const int candH = int(sh) * FaceMask::kSoftPx;
						if ((hintW > 0 && candW < hintW) || (hintH > 0 && candH < hintH))
							continue;
						FaceMask::View cand;
						cand.data = p;
						cand.bytes = faceBytes.size();
						cand.grid.width = candW;
						cand.grid.height = candH;
						if (cand.Valid())
						{
							outGrid = cand.grid;
							return true;
						}
					}
				}
			}
			outGrid.width = hintW;
			outGrid.height = hintH;
			return false;
		}

		FocusMap::Geometry ResolveFocusGeometry(size_t focusBytes, int focusW, int focusH, int sourceW, int sourceH,
			const FaceMask::Grid* faceGrid, int cropW, int cropH)
		{
			const int candidates[4][2] = {
				{ focusW, focusH },
				{ sourceW, sourceH },
				{ faceGrid != nullptr ? faceGrid->width : 0, faceGrid != nullptr ? faceGrid->height : 0 },
				{ cropW, cropH }
			};
			for (int i = 0; i < 4; ++i)
			{
				const int cw = candidates[i][0];
				const int ch = candidates[i][1];
				if (cw <= 0 || ch <= 0)
					continue;
				const FocusMap::Geometry g = FocusMap::Geometry::Make(cw, ch);
				if (g.Blocks() * size_t(FocusMap::kBytesPerBlock) == focusBytes)
					return g;
			}
			return FocusMap::Geometry::Make((std::max)(cropW, 0), (std::max)(cropH, 0));
		}



		Homography3x3 ScaleHomographyForRebase(const Homography3x3& hNat, double sx, double sy)
		{
			if (!hNat.valid)
				return Homography3x3{};
			if (!std::isfinite(sx) || !std::isfinite(sy) || sx <= 1e-4 || sy <= 1e-4 ||
			    (std::fabs(sx - 1.0) <= 1e-6 && std::fabs(sy - 1.0) <= 1e-6))
			{
				return hNat;
			}
			const double ax = 0.5 * (sx - 1.0);
			const double ay = 0.5 * (sy - 1.0);
			const double invSx = 1.0 / sx;
			const double invSy = 1.0 / sy;
			const double bx = 0.5 * (invSx - 1.0);
			const double by = 0.5 * (invSy - 1.0);
			const double A[9] = { sx, 0.0, ax, 0.0, sy, ay, 0.0, 0.0, 1.0 };
			const double Ainv[9] = { invSx, 0.0, bx, 0.0, invSy, by, 0.0, 0.0, 1.0 };
			double tmp[9] = {};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					tmp[r * 3 + c] = hNat.h[r * 3 + 0] * Ainv[0 * 3 + c] + hNat.h[r * 3 + 1] * Ainv[1 * 3 + c] + hNat.h[r * 3 + 2] * Ainv[2 * 3 + c];
			double M[9] = {};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					M[r * 3 + c] = A[r * 3 + 0] * tmp[0 * 3 + c] + A[r * 3 + 1] * tmp[1 * 3 + c] + A[r * 3 + 2] * tmp[2 * 3 + c];
			if (!std::isfinite(M[8]) || std::fabs(M[8]) <= kSolveNumericalFloor)
				return Homography3x3{};
			Homography3x3 out;
			for (int i = 0; i < 9; ++i)
			{
				out.h[i] = M[i] / M[8];
				if (!std::isfinite(out.h[i]))
					return Homography3x3{};
			}
			out.h[8] = 1.0;
			out.valid = true;
			return out;
		}



		FaceMaskCellsResult OffsetCropLocalFaceMaskToFullPlane(
			const FaceMask::View& cropFaceView,
			const TdCellGrid& fullGrid,
			bool faceWanted,
			StandInRegistry* standIns,
			float cropOriginX,
			float cropOriginY,
			int cropW,
			int cropH)
		{
			const TdCellGrid cropGrid = TdCellGrid::ForFrame(cropW, cropH);
			FaceMaskCellsResult cropRes = FaceMaskCellsFrom(cropFaceView, cropGrid, faceWanted, nullptr);
			if (!cropRes.produced || !fullGrid.Valid() || !cropGrid.Valid())
				return FaceMaskCellsFrom(cropFaceView, fullGrid, faceWanted, standIns);
			FaceMaskCellsResult out;
			out.produced = true;
			out.detectorRan = cropFaceView.DetectorRan();
			out.faces = cropFaceView.FaceCount();
			out.mask.cellsW = fullGrid.cellsW;
			out.mask.cellsH = fullGrid.cellsH;
			out.mask.cells.assign(fullGrid.Cells(), uint8_t(0));
			const int ox = RampMath::ClampFiniteFloorToInt(cropOriginX, 0, fullGrid.cellsW * QualityPattern::kBlockGridCellEdge);
			const int oy = RampMath::ClampFiniteFloorToInt(cropOriginY, 0, fullGrid.cellsH * QualityPattern::kBlockGridCellEdge);
			const int cellEdge = QualityPattern::kBlockGridCellEdge;
			const uint8_t* cropCells = cropFaceView.Valid() ? cropFaceView.Cells() : nullptr;
			const int sw = cropFaceView.grid.CellsW();
			const int sh = cropFaceView.grid.CellsH();
			for (int cy = 0; cy < fullGrid.cellsH; ++cy)
			{
				const int py0 = cy * cellEdge;
				const int py1 = py0 + cellEdge;
				const int ly0 = (std::max)(0, py0 - oy);
				const int ly1 = (std::min)(cropH, py1 - oy);
				if (ly1 <= ly0)
					continue;
				for (int cx = 0; cx < fullGrid.cellsW; ++cx)
				{
					const int px0 = cx * cellEdge;
					const int px1 = px0 + cellEdge;
					const int lx0 = (std::max)(0, px0 - ox);
					const int lx1 = (std::min)(cropW, px1 - ox);
					if (lx1 <= lx0)
						continue;
					bool hit = false;
					if (cropCells != nullptr && sw > 0 && sh > 0)
					{
						const int sx0 = (std::max)(0, (std::min)(sw - 1, lx0 / FaceMask::kCellPx));
						const int sx1 = (std::max)(sx0, (std::min)(sw - 1, (lx1 - 1) / FaceMask::kCellPx));
						const int sy0 = (std::max)(0, (std::min)(sh - 1, ly0 / FaceMask::kCellPx));
						const int sy1 = (std::max)(sy0, (std::min)(sh - 1, (ly1 - 1) / FaceMask::kCellPx));
						for (int sy = sy0; sy <= sy1 && !hit; ++sy)
							for (int sx = sx0; sx <= sx1 && !hit; ++sx)
								hit = (cropCells[static_cast<size_t>(sy) * static_cast<size_t>(sw) + static_cast<size_t>(sx)] >= kFaceCellMaskedU8);
					}
					else
					{
						const int lcx0 = lx0 / cellEdge;
						const int lcx1 = (std::min)(cropGrid.cellsW - 1, (lx1 - 1) / cellEdge);
						const int lcy0 = ly0 / cellEdge;
						const int lcy1 = (std::min)(cropGrid.cellsH - 1, (ly1 - 1) / cellEdge);
						for (int lcy = lcy0; lcy <= lcy1 && !hit; ++lcy)
							for (int lcx = lcx0; lcx <= lcx1 && !hit; ++lcx)
								hit = (cropRes.mask.cells[static_cast<size_t>(lcy) * static_cast<size_t>(cropGrid.cellsW) + static_cast<size_t>(lcx)] != 0u);
					}
					if (hit)
						out.mask.cells[static_cast<size_t>(cy) * static_cast<size_t>(fullGrid.cellsW) + static_cast<size_t>(cx)] = 1u;
				}
			}
			out.note = out.faces > 0
				? "face mask: " + std::to_string(out.faces) + " face(s), " + std::to_string(out.mask.Count()) + " cells masked"
				: std::string("face mask: no face found");
			if (out.faces > 0 && standIns != nullptr)
				standIns->Engage(StandInKind::FaceNonRigidMask, out.note.c_str());
			return out;
		}

		FocusCellsResult OffsetCropLocalFocusToFullPlane(
			const FocusMap::Geometry& cropGeom,
			const uint8_t* focusData,
			size_t focusBytes,
			const TdCellGrid& fullGrid,
			StandInRegistry* standIns,
			float cropOriginX,
			float cropOriginY,
			int cropW,
			int cropH)
		{
			const TdCellGrid cropGrid = TdCellGrid::ForFrame(cropW, cropH);
			FocusCellsResult cropRes = FocusCellsFrom(cropGeom, focusData, focusBytes, cropGrid, standIns);
			if (!cropRes.produced || !fullGrid.Valid() || !cropGrid.Valid())
				return FocusCellsFrom(cropGeom, focusData, focusBytes, fullGrid, standIns);
			FocusCellsResult out;
			out.produced = true;
			out.focusChange.cellsW = fullGrid.cellsW;
			out.focusChange.cellsH = fullGrid.cellsH;
			out.focusChange.cells.assign(fullGrid.Cells(), uint8_t(0));
			out.inFocusConf.assign(fullGrid.Cells(), 1.0);
			const int ox = RampMath::ClampFiniteFloorToInt(cropOriginX, 0, fullGrid.cellsW * QualityPattern::kBlockGridCellEdge);
			const int oy = RampMath::ClampFiniteFloorToInt(cropOriginY, 0, fullGrid.cellsH * QualityPattern::kBlockGridCellEdge);
			const int cellEdge = QualityPattern::kBlockGridCellEdge;
			size_t changedCount = 0;
			for (int cy = 0; cy < fullGrid.cellsH; ++cy)
			{
				const int py0 = cy * cellEdge;
				const int py1 = py0 + cellEdge;
				const int ly0 = (std::max)(0, py0 - oy);
				const int ly1 = (std::min)(cropH, py1 - oy);
				if (ly1 <= ly0)
					continue;
				const int lcy0 = ly0 / cellEdge;
				const int lcy1 = (std::min)(cropGrid.cellsH - 1, (ly1 - 1) / cellEdge);
				for (int cx = 0; cx < fullGrid.cellsW; ++cx)
				{
					const int px0 = cx * cellEdge;
					const int px1 = px0 + cellEdge;
					const int lx0 = (std::max)(0, px0 - ox);
					const int lx1 = (std::min)(cropW, px1 - ox);
					if (lx1 <= lx0)
						continue;
					const int lcx0 = lx0 / cellEdge;
					const int lcx1 = (std::min)(cropGrid.cellsW - 1, (lx1 - 1) / cellEdge);
					uint8_t chg = 0u;
					double minConf = 1.0;
					for (int lcy = lcy0; lcy <= lcy1; ++lcy)
					{
						for (int lcx = lcx0; lcx <= lcx1; ++lcx)
						{
							const size_t li = static_cast<size_t>(lcy) * static_cast<size_t>(cropGrid.cellsW) + static_cast<size_t>(lcx);
							if (li < cropRes.focusChange.cells.size() && cropRes.focusChange.cells[li] != 0u)
								chg = 1u;
							if (li < cropRes.inFocusConf.size())
								minConf = (std::min)(minConf, cropRes.inFocusConf[li]);
						}
					}
					const size_t fi = static_cast<size_t>(cy) * static_cast<size_t>(fullGrid.cellsW) + static_cast<size_t>(cx);
					out.focusChange.cells[fi] = chg;
					out.inFocusConf[fi] = minConf;
					if (chg != 0u)
						++changedCount;
				}
			}
			out.note = "focus map: " + std::to_string(changedCount) + " focus-change cells";
			return out;
		}

	}

		const char* HorizonShortTag(HorizonLevel lv)
		{
			switch (lv)
			{
			case HorizonLevel::FullH0:         return "H0";
			case HorizonLevel::TrimmedH1:      return "H1";
			case HorizonLevel::RenderAssistH2: return "H2-assist";
			case HorizonLevel::BackwardOnlyH3: return "H3-bwd";
			case HorizonLevel::LateCarryH4:    return "H4-late-carry";
			case HorizonLevel::PassthroughOff: return "passthrough";
			}
			return "H0";
		}

		// Recovers FaceMask's own grid from exact producer raster metadata when known, or from its payload header
		// (cellsW x cellsH at bytes 8..11) and exact payload length (kFixedBytes + cellsW * cellsH + softW * softH).

		ActiveRect ActiveRectFromFrame(const pl_frame& frame, int w, int h)
		{
			if (w <= 0 || h <= 0 ||
				!std::isfinite(frame.crop.x0) || !std::isfinite(frame.crop.y0) ||
				!std::isfinite(frame.crop.x1) || !std::isfinite(frame.crop.y1))
			{
				return ActiveRect{ 0, 0, w, h };
			}
			const double wf = static_cast<double>(w);
			const double hf = static_cast<double>(h);
			const double cx0 = (std::max)(0.0, (std::min)(wf, static_cast<double>((std::min)(frame.crop.x0, frame.crop.x1))));
			const double cx1 = (std::max)(0.0, (std::min)(wf, static_cast<double>((std::max)(frame.crop.x0, frame.crop.x1))));
			const double cy0 = (std::max)(0.0, (std::min)(hf, static_cast<double>((std::min)(frame.crop.y0, frame.crop.y1))));
			const double cy1 = (std::max)(0.0, (std::min)(hf, static_cast<double>((std::max)(frame.crop.y0, frame.crop.y1))));
			if (!(cx1 > cx0) || !(cy1 > cy0))
				return ActiveRect{ 0, 0, w, h };
			ActiveRect r;
			r.x0 = (std::max)(0, (std::min)(w - 1, static_cast<int>(std::floor(cx0))));
			r.y0 = (std::max)(0, (std::min)(h - 1, static_cast<int>(std::floor(cy0))));
			r.x1 = (std::max)(r.x0 + 1, (std::min)(w, static_cast<int>(std::ceil(cx1))));
			r.y1 = (std::max)(r.y0 + 1, (std::min)(h, static_cast<int>(std::ceil(cy1))));
			return r;
		}

		YCbCrMatrixSpec MatrixSpecForColorSpace(const pl_color_repr& repr, const pl_color_space& color)
		{
			return YCbCrMatrixSpec::FromColorSystem(repr.sys, color.primaries);
		}

		// Unpack 1-component normalized plane -> R16 (lossless raw UNORM recY + affine bridge cleanY) / R32F signal codes.
		const char* const kShaderUnpackLumaCodesBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_W || p.y >= TD_BR_H)
    return;
const float TD_NATIVE16_ZERO_NORM = 11520.0 / 65535.0;
float storeZero = (abs(u_store_scale - 1.0) > 1e-5) ? TD_NATIVE16_ZERO_NORM : 0.0;
#if !defined(TD_BR_CLEAN_ONLY) || !TD_BR_CLEAN_ONLY
float rawV = texelFetch(src_plane, p, 0).r;
#if defined(TD_BR_REC_RAW_UNORM) && TD_BR_REC_RAW_UNORM
imageStore(out_rec_y, p, vec4(rawV, 0.0, 0.0, 0.0));
#if defined(TD_BR_CLEAN_FROM_SRC) && TD_BR_CLEAN_FROM_SRC
float ringCode = storeZero + rawV * (u_store_scale / max(u_code_unit, 1e-12));
imageStore(out_clean_y, p, vec4(ringCode, 0.0, 0.0, 0.0));
#endif
#else
float recCode = storeZero + rawV * (u_store_scale / max(u_code_unit, 1e-12));
imageStore(out_rec_y, p, vec4(recCode, 0.0, 0.0, 0.0));
#endif
#endif
#if defined(TD_BR_HAS_P10) && TD_BR_HAS_P10
vec4 gs = gs_fetch(p);
// F26: u_p10_code_scale converts P10 split codes into TD's native sourceBits code domain (1.0 exact, DepthScale(sourceBits) on Q6 rescale).
float cleanCode = storeZero + (gs.w + gs.x + gs.y) * u_p10_code_scale * u_store_scale;
imageStore(out_clean_y, p, vec4(cleanCode, 0.0, 0.0, 0.0));
#endif
)GLSL";

		// Pack 2-plane or 3-plane normalized chroma -> RG16 (lossless raw UNORM curUv + affine P10c cleanUv) / RG32F signal codes.
		const char* const kShaderUnpackChromaCodesBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_CW || p.y >= TD_BR_CH)
    return;
const float TD_NATIVE16_ZERO_NORM = 11520.0 / 65535.0;
float storeZero = (abs(u_store_scale_c - 1.0) > 1e-5) ? TD_NATIVE16_ZERO_NORM : 0.0;
#if defined(TD_BR_UV_RAW_UNORM) && TD_BR_UV_RAW_UNORM
#if defined(TD_BR_SEMIPLANAR) && TD_BR_SEMIPLANAR
vec2 rawUv = texelFetch(src_uv, p, 0).rg;
float cb = (u_swap_uv > 0.5) ? rawUv.y : rawUv.x;
float cr = (u_swap_uv > 0.5) ? rawUv.x : rawUv.y;
#else
float cb = texelFetch(src_cb, p, 0).r;
float cr = texelFetch(src_cr, p, 0).r;
#endif
#else
float invCu = u_store_scale_c / max(u_code_unit_c, 1e-12);
#if defined(TD_BR_SEMIPLANAR) && TD_BR_SEMIPLANAR
vec2 rawUv = texelFetch(src_uv, p, 0).rg;
float cb = storeZero + (u_swap_uv > 0.5 ? rawUv.y : rawUv.x) * invCu;
float cr = storeZero + (u_swap_uv > 0.5 ? rawUv.x : rawUv.y) * invCu;
#else
float cb = storeZero + texelFetch(src_cb, p, 0).r * invCu;
float cr = storeZero + texelFetch(src_cr, p, 0).r * invCu;
#endif
#endif
imageStore(out_uv_codes, p, vec4(cb, cr, 0.0, 0.0));
#if defined(TD_BR_HAS_P10C) && TD_BR_HAS_P10C
vec4 g0 = gs_fetch(p);
vec4 g1 = gs_fetch_cr(p);
float c0 = storeZero + (g0.w + g0.x + g0.y) * u_store_scale_c;
float c1 = storeZero + (g1.w + g1.x + g1.y) * u_store_scale_c;
float cleanCb = (u_swap_uv_p10c > 0.5) ? c1 : c0;
float cleanCr = (u_swap_uv_p10c > 0.5) ? c0 : c1;
imageStore(out_clean_uv_codes, p, vec4(cleanCb, cleanCr, 0.0, 0.0));
#endif
)GLSL";

		// Copy already-unpacked RG32F UV codes into chroma history slot without re-unpacking raw source planes.
		const char* const kShaderCopyUvCodesBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_CW || p.y >= TD_BR_CH)
    return;
vec2 uv = texelFetch(in_uv_codes, p, 0).xy;
imageStore(out_uv_codes, p, vec4(uv.x, uv.y, 0.0, 0.0));
)GLSL";

		// Repack R32F luma signal codes -> stage output plane 0 (normalized = code * u_code_unit).
		const char* const kShaderRepackLumaPlaneBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_W || p.y >= TD_BR_H)
    return;
float yCode = texelFetch(in_y_codes, p, 0).r;
imageStore(out_plane_y, p, vec4(yCode * u_code_unit, 0.0, 0.0, 0.0));
)GLSL";

		// F2 Inline Chroma Delta Apply + Repack: reads received UV (lossless raw RG16 or RG32F codes) + coded_delta (RG32F)
		// and writes directly to 2-plane semiplanar RG or 3-plane planar Cb + Cr (bit-exact passthrough when delta == 0!).
		const char* const kShaderRepackChromaPlanesBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_CW || p.y >= TD_BR_CH)
    return;
vec2 rawUvCode = texelFetch(in_uv_codes, p, 0).xy;
vec2 uvCode = rawUvCode * u_rec_code_scale_c;
vec2 d = texelFetch(in_coded_delta, p, 0).xy;
float dCb = ((floatBitsToUint(d.x) & 0x7F800000u) == 0x7F800000u) ? 0.0 : d.x;
float dCr = ((floatBitsToUint(d.y) & 0x7F800000u) == 0x7F800000u) ? 0.0 : d.y;
float cbN = 0.0;
if ((floatBitsToUint(rawUvCode.x) & 0x7F800000u) != 0x7F800000u)
{
    float cand = uvCode.x + dCb;
    cbN = (dCb != 0.0 && ((floatBitsToUint(cand) & 0x7F800000u) != 0x7F800000u)) ? (cand * u_code_unit_c) : (rawUvCode.x * u_rec_norm_scale_c);
}
float crN = 0.0;
if ((floatBitsToUint(rawUvCode.y) & 0x7F800000u) != 0x7F800000u)
{
    float cand = uvCode.y + dCr;
    crN = (dCr != 0.0 && ((floatBitsToUint(cand) & 0x7F800000u) != 0x7F800000u)) ? (cand * u_code_unit_c) : (rawUvCode.y * u_rec_norm_scale_c);
}
#if defined(TD_BR_SEMIPLANAR) && TD_BR_SEMIPLANAR
vec2 packedUv = (u_swap_uv > 0.5) ? vec2(crN, cbN) : vec2(cbN, crN);
imageStore(out_plane_uv, p, vec4(packedUv.x, packedUv.y, 0.0, 0.0));
#else
imageStore(out_plane_cb, p, vec4(cbN, 0.0, 0.0, 0.0));
imageStore(out_plane_cr, p, vec4(crN, 0.0, 0.0, 0.0));
#endif
)GLSL";

		// M4-01 + SEAM-12 + AUD-01 + P0-02 + Wave D: Pack VerifiedField / P2 FlowBridge / CPU motion + projective camera homography into TD's 3*cw x ch atlas.
		const char* const kShaderPackMotionAtlasBody = R"GLSL(
#ifndef TD_BR_MIN_CONF
#define TD_BR_MIN_CONF 0.05
#endif
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_MCW || p.y >= TD_BR_MCH)
    return;
vec2 vScale = max(vec2(u_vec_scale_x, u_vec_scale_y), vec2(1e-4));
float fbScale = max(vScale.x, vScale.y);
vec2 cellCenter = (vec2(p) + vec2(0.5)) * float(TD_BR_CELL_PX) - vec2(0.5);
ivec2 srcP = ivec2(floor(((vec2(p) + vec2(0.5)) * float(TD_BR_CELL_PX)) / (16.0 * vScale)));

bool prevCamOk = false;
vec2 prevCamVec = vec2(0.0);
#if defined(TD_BR_HAS_PREV_CAM) && TD_BR_HAS_PREV_CAM
{
    float phw = u_ph1.z * cellCenter.x + u_ph1.w * cellCenter.y + u_ph2.x;
    if (!td_br_is_bad(phw) && abs(phw) > TD_BR_HOMOG_W_FLOOR)
    {
        float psx = (u_ph0.x * cellCenter.x + u_ph0.y * cellCenter.y + u_ph0.z) / phw;
        float psy = (u_ph0.w * cellCenter.x + u_ph1.x * cellCenter.y + u_ph1.y) / phw;
        if (!td_br_is_bad(psx) && !td_br_is_bad(psy))
        {
            prevCamVec = vec2(psx - cellCenter.x, psy - cellCenter.y);
            prevCamOk = true;
        }
    }
}
#endif

vec4 mv0 = vec4(0.0);
vec4 mm0 = vec4(0.0, 0.0, 0.0, -1.0);
if (u_has_prev > 0.5)
{
    ivec2 fieldSz0 = max(textureSize(prev_field_tex, 0), ivec2(1));
    ivec2 sp = clamp(srcP, ivec2(0), fieldSz0 - ivec2(1));
    vec4 fBest = texelFetch(prev_field_tex, sp, 0);
    bool ok = (fBest.z > TD_BR_MIN_CONF) && !td_br_is_bad(fBest.x) && !td_br_is_bad(fBest.y) && !td_br_is_bad(fBest.z);
    vec2 vPx = vec2(0.0);
    float fbPx0 = -1.0;
    if (u_prev_is_fwd > 0.5)
    {
        float stepScale = abs(u_prev_sign) / 16.0;
        vec2 qFp = vec2(sp);
        for (int it = 0; it < 3; ++it)
        {
            ivec2 qi = clamp(ivec2(floor(qFp + 0.5)), ivec2(0), fieldSz0 - ivec2(1));
            vec4 fq = texelFetch(prev_field_tex, qi, 0);
            if ((fq.z > TD_BR_MIN_CONF) && !td_br_is_bad(fq.x) && !td_br_is_bad(fq.y))
                qFp = clamp(vec2(sp) - fq.xy * stepScale, vec2(0.0), vec2(fieldSz0 - ivec2(1)));
        }
        ivec2 cFp = clamp(ivec2(floor(qFp + 0.5)), ivec2(0), fieldSz0 - ivec2(1));
        float bestScore = 1e9;
        float bestDist = 1e9;
        vec4 candBest = vec4(0.0);
        bool found = false;
        for (int pass = 0; pass < 2; ++pass)
        {
            ivec2 baseC = (pass == 0) ? sp : cFp;
            if (pass == 1 && baseC == sp)
                continue;
            for (int dy = -1; dy <= 1; ++dy)
            {
                for (int dx = -1; dx <= 1; ++dx)
                {
                    ivec2 rawQ = baseC + ivec2(dx, dy);
                    if (rawQ.x < 0 || rawQ.x >= fieldSz0.x || rawQ.y < 0 || rawQ.y >= fieldSz0.y)
                        continue;
                    vec4 fq = texelFetch(prev_field_tex, rawQ, 0);
                    if (!((fq.z > TD_BR_MIN_CONF) && !td_br_is_bad(fq.x) && !td_br_is_bad(fq.y)))
                        continue;
                    vec2 dispCell = fq.xy * stepScale;
                    float dist = length((vec2(rawQ) + dispCell) - vec2(sp));
                    if (dist <= 1.5)
                    {
                        float score = dist;
                        if (score < bestScore)
                        {
                            bestScore = score;
                            bestDist = dist;
                            candBest = fq;
                            found = true;
                        }
                    }
                }
            }
        }
        if (found && bestDist <= 1.5)
        {
            fBest = candBest;
            ok = !td_br_is_bad(fBest.z) && (fBest.z > TD_BR_MIN_CONF);
            vPx = -fBest.xy * abs(u_prev_sign) * vScale;
        }
        else
        {
            ok = false;
            vPx = vec2(0.0);
        }
        fbPx0 = -1.0;
    }
    else
    {
        vec2 vBwdSrc = fBest.xy * u_prev_sign;
        vPx = vBwdSrc * vScale;
#if defined(TD_BR_PREV_HAS_OPP) && TD_BR_PREV_HAS_OPP
        if (ok)
        {
            // P3-Atlas: 4-tap manual bilinear texelFetch on prev_opp_tex (eliminates up to 11.31 px integer grid-snap FB error).
            ivec2 oppSz0 = max(textureSize(prev_opp_tex, 0), ivec2(1));
            vec2 oppPos = clamp(vec2(sp) + vBwdSrc / 16.0, vec2(0.0), vec2(oppSz0 - ivec2(1)));
            ivec2 q00 = ivec2(floor(oppPos));
            ivec2 q11 = min(q00 + ivec2(1), oppSz0 - ivec2(1));
            vec2 fr = clamp(oppPos - vec2(q00), vec2(0.0), vec2(1.0));
            vec4 o00 = texelFetch(prev_opp_tex, q00, 0);
            vec4 o10 = texelFetch(prev_opp_tex, ivec2(q11.x, q00.y), 0);
            vec4 o01 = texelFetch(prev_opp_tex, ivec2(q00.x, q11.y), 0);
            vec4 o11 = texelFetch(prev_opp_tex, q11, 0);
            float w00 = (1.0 - fr.x) * (1.0 - fr.y) * ((o00.z > TD_BR_MIN_CONF && !td_br_is_bad(o00.x) && !td_br_is_bad(o00.y)) ? 1.0 : 0.0);
            float w10 = fr.x * (1.0 - fr.y) * ((o10.z > TD_BR_MIN_CONF && !td_br_is_bad(o10.x) && !td_br_is_bad(o10.y)) ? 1.0 : 0.0);
            float w01 = (1.0 - fr.x) * fr.y * ((o01.z > TD_BR_MIN_CONF && !td_br_is_bad(o01.x) && !td_br_is_bad(o01.y)) ? 1.0 : 0.0);
            float w11 = fr.x * fr.y * ((o11.z > TD_BR_MIN_CONF && !td_br_is_bad(o11.x) && !td_br_is_bad(o11.y)) ? 1.0 : 0.0);
            float wSum = w00 + w10 + w01 + w11;
            if (wSum > 0.25)
            {
                vec2 oppMv = (w00 * o00.xy + w10 * o10.xy + w01 * o01.xy + w11 * o11.xy) / wSum;
                fbPx0 = length((vBwdSrc + oppMv * abs(u_prev_sign)) * vScale);
            }
        }
#elif defined(TD_BR_PREV_W_IS_FB) && TD_BR_PREV_W_IS_FB
        if (ok && !td_br_is_bad(fBest.w) && fBest.w >= 0.0)
            fbPx0 = fBest.w * fbScale;
#endif
    }
    vec2 camV0 = prevCamOk ? prevCamVec : vPx;
    float cls0 = (!prevCamOk || (ok && length(vPx - prevCamVec) < (2.0 * TD_BR_STILL_SPEED)))
        ? float(TD_BR_CLS_CAMERA)
        : float(TD_BR_CLS_OBJECT);
    float conf0 = ok ? clamp(fBest.z, 0.0, 1.0) : 0.0;
    mv0 = ok ? vec4(vPx.x, vPx.y, camV0.x, camV0.y) : vec4(0.0);
    mm0 = vec4(cls0, ok ? 1.0 : 0.0, conf0, ok ? fbPx0 : -1.0);
}
else if (prevCamOk)
{
    mv0 = vec4(prevCamVec.x, prevCamVec.y, prevCamVec.x, prevCamVec.y);
    mm0 = vec4(float(TD_BR_CLS_CAMERA), 1.0, 1.0, -1.0);
}
imageStore(out_mv, p, mv0);
imageStore(out_mm, p, mm0);

bool nextCamOk = false;
vec2 nextCamVec = vec2(0.0);
#if defined(TD_BR_HAS_NEXT_CAM) && TD_BR_HAS_NEXT_CAM
{
    float nhw = u_nh1.z * cellCenter.x + u_nh1.w * cellCenter.y + u_nh2.x;
    if (!td_br_is_bad(nhw) && abs(nhw) > TD_BR_HOMOG_W_FLOOR)
    {
        float nsx = (u_nh0.x * cellCenter.x + u_nh0.y * cellCenter.y + u_nh0.z) / nhw;
        float nsy = (u_nh0.w * cellCenter.x + u_nh1.x * cellCenter.y + u_nh1.y) / nhw;
        if (!td_br_is_bad(nsx) && !td_br_is_bad(nsy))
        {
            nextCamVec = vec2(nsx - cellCenter.x, nsy - cellCenter.y);
            nextCamOk = true;
        }
    }
}
#endif

vec4 mv1 = vec4(0.0);
vec4 mm1 = vec4(0.0, 0.0, 0.0, -1.0);
if (u_has_next > 0.5)
{
    ivec2 fieldSz1 = max(textureSize(next_field_tex, 0), ivec2(1));
    ivec2 sp = clamp(srcP, ivec2(0), fieldSz1 - ivec2(1));
    vec4 f = texelFetch(next_field_tex, sp, 0);
    bool ok = (f.z > TD_BR_MIN_CONF) && !td_br_is_bad(f.x) && !td_br_is_bad(f.y) && !td_br_is_bad(f.z);
    vec2 vFwdSrc = f.xy * u_next_sign;
    vec2 vPx1 = vFwdSrc * vScale;
    float fbPx1 = -1.0;
#if defined(TD_BR_NEXT_HAS_OPP) && TD_BR_NEXT_HAS_OPP
    if (ok)
    {
        ivec2 oppSz1 = max(textureSize(next_opp_tex, 0), ivec2(1));
        vec2 oppPos1 = clamp(vec2(sp) + vFwdSrc / 16.0, vec2(0.0), vec2(oppSz1 - ivec2(1)));
        ivec2 q00_1 = ivec2(floor(oppPos1));
        ivec2 q11_1 = min(q00_1 + ivec2(1), oppSz1 - ivec2(1));
        vec2 fr1 = clamp(oppPos1 - vec2(q00_1), vec2(0.0), vec2(1.0));
        vec4 n00 = texelFetch(next_opp_tex, q00_1, 0);
        vec4 n10 = texelFetch(next_opp_tex, ivec2(q11_1.x, q00_1.y), 0);
        vec4 n01 = texelFetch(next_opp_tex, ivec2(q00_1.x, q11_1.y), 0);
        vec4 n11 = texelFetch(next_opp_tex, q11_1, 0);
        float wn00 = (1.0 - fr1.x) * (1.0 - fr1.y) * ((n00.z > TD_BR_MIN_CONF && !td_br_is_bad(n00.x) && !td_br_is_bad(n00.y)) ? 1.0 : 0.0);
        float wn10 = fr1.x * (1.0 - fr1.y) * ((n10.z > TD_BR_MIN_CONF && !td_br_is_bad(n10.x) && !td_br_is_bad(n10.y)) ? 1.0 : 0.0);
        float wn01 = (1.0 - fr1.x) * fr1.y * ((n01.z > TD_BR_MIN_CONF && !td_br_is_bad(n01.x) && !td_br_is_bad(n01.y)) ? 1.0 : 0.0);
        float wn11 = fr1.x * fr1.y * ((n11.z > TD_BR_MIN_CONF && !td_br_is_bad(n11.x) && !td_br_is_bad(n11.y)) ? 1.0 : 0.0);
        float wnSum = wn00 + wn10 + wn01 + wn11;
        if (wnSum > 0.25)
        {
            vec2 oppMv1 = (wn00 * n00.xy + wn10 * n10.xy + wn01 * n01.xy + wn11 * n11.xy) / wnSum;
            fbPx1 = length((vFwdSrc + oppMv1 * abs(u_next_sign)) * vScale);
        }
    }
#elif defined(TD_BR_NEXT_W_IS_FB) && TD_BR_NEXT_W_IS_FB
    if (ok && !td_br_is_bad(f.w) && f.w >= 0.0)
        fbPx1 = f.w * fbScale;
#endif
    vec2 camV1 = nextCamOk ? nextCamVec : vPx1;
    float cls1 = (!nextCamOk || (ok && length(vPx1 - nextCamVec) < (2.0 * TD_BR_STILL_SPEED)))
        ? float(TD_BR_CLS_CAMERA)
        : float(TD_BR_CLS_OBJECT);
    float conf1 = ok ? clamp(f.z, 0.0, 1.0) : 0.0;
    mv1 = ok ? vec4(vPx1.x, vPx1.y, camV1.x, camV1.y) : vec4(0.0);
    mm1 = vec4(cls1, ok ? 1.0 : 0.0, conf1, ok ? fbPx1 : -1.0);
}
else if (nextCamOk)
{
    mv1 = vec4(nextCamVec.x, nextCamVec.y, nextCamVec.x, nextCamVec.y);
    mm1 = vec4(float(TD_BR_CLS_CAMERA), 1.0, 1.0, -1.0);
}
imageStore(out_mv, ivec2(p.x + TD_BR_MCW, p.y), mv1);
imageStore(out_mm, ivec2(p.x + TD_BR_MCW, p.y), mm1);

// Slot 2 (carry): 1-hop backward t -> t-1 when hasCarry1/LateCarry, or multi-hop composed H_{cur->anchor} when TD_BR_HAS_CARRY_CAM.
vec4 mv2 = (u_has_carry1 > 0.5) ? mv0 : vec4(0.0);
vec4 mm2 = (u_has_carry1 > 0.5) ? mm0 : vec4(0.0, 0.0, 0.0, -1.0);
#if defined(TD_BR_HAS_CARRY_CAM) && TD_BR_HAS_CARRY_CAM
if (!(u_has_carry1 > 0.5))
{
    float chw2 = u_ch1.z * cellCenter.x + u_ch1.w * cellCenter.y + u_ch2.x;
    if (!td_br_is_bad(chw2) && abs(chw2) > TD_BR_HOMOG_W_FLOOR)
    {
        float csx = (u_ch0.x * cellCenter.x + u_ch0.y * cellCenter.y + u_ch0.z) / chw2;
        float csy = (u_ch0.w * cellCenter.x + u_ch1.x * cellCenter.y + u_ch1.y) / chw2;
        if (!td_br_is_bad(csx) && !td_br_is_bad(csy))
        {
            vec2 cVec = vec2(csx - cellCenter.x, csy - cellCenter.y);
            mv2 = vec4(cVec.x, cVec.y, cVec.x, cVec.y);
            mm2 = vec4(float(TD_BR_CLS_CAMERA), 1.0, 1.0, -1.0);
        }
    }
}
#endif
imageStore(out_mv, ivec2(p.x + 2 * TD_BR_MCW, p.y), mv2);
imageStore(out_mm, ivec2(p.x + 2 * TD_BR_MCW, p.y), mm2);
)GLSL";



		int ScaledRebaseDim(int size, double factor)
		{
			if (size <= 0)
				return 0;
			if (!std::isfinite(factor) || factor <= 0.0 || std::fabs(factor - 1.0) <= 1e-6)
				return size;
			return (std::max)(1, static_cast<int>(std::lround(static_cast<double>(size) * factor)));
		}

		bool ResolveTdPairCamera(
			Vpv::Skeleton::IExternalDemand* demand,
			const void* host,
			uint64_t pairFrom,
			uint64_t pairTo,
			bool forward,
			const ActiveRect& nativeAr,
			double scaleX,
			double scaleY,
			Homography3x3& outH)
		{
			outH = Homography3x3{};
			if (demand == nullptr || host == nullptr || pairTo == 0u)
				return false;
			const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(host, pairTo);
			if (!fm.Valid())
				return false;
			auto pairMatches = [pairFrom, pairTo](const CameraModel::CameraMotion& m) -> bool {
				return (m.pairFrom == 0u && m.pairTo == 0u && m.seq == pairTo) ||
				       (m.pairFrom == pairFrom && m.pairTo == pairTo);
			};
			CameraModel::CameraMotion cm{};
			bool decoded = false;
			VpSkeleton::AcquireResult p9 = fm.memo->TryReadPublishedCpu(VpSkeleton::kP9CameraSmoothed, pairTo);
			if (!p9.Ok() &&
			    !fm.memo->Released(pairTo) &&
			    !fm.memo->AheadOfSeal(pairTo) &&
			    fm.memo->IsAdmittedSeq(pairTo) &&
			    fm.memo->HasOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu) &&
			    (fm.memo->TryReadPublishedCpu(VpSkeleton::kP7CameraFit, pairTo).Ok() ||
			     fm.memo->HasOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu)))
			{
				p9 = fm.memo->Acquire(VpSkeleton::kP9CameraSmoothed, pairTo, VpSkeleton::AcquireForm::Cpu);
			}
			if (p9.Ok() && p9.cpu != nullptr && p9.cpuBytes > 0u &&
			    CameraLink::DecodeSmoothedPod(p9.cpu, p9.cpuBytes, cm) && pairMatches(cm))
			{
				decoded = true;
			}
			else
			{
				VpSkeleton::AcquireResult p7 = fm.memo->TryReadPublishedCpu(VpSkeleton::kP7CameraFit, pairTo);
				if (!p7.Ok() &&
				    !fm.memo->Released(pairTo) &&
				    !fm.memo->AheadOfSeal(pairTo) &&
				    fm.memo->IsAdmittedSeq(pairTo) &&
				    fm.memo->HasOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu))
				{
					p7 = fm.memo->Acquire(VpSkeleton::kP7CameraFit, pairTo, VpSkeleton::AcquireForm::Cpu);
				}
				if (p7.Ok() && p7.cpu != nullptr && p7.cpuBytes > 0u &&
				    CameraLink::DecodeRecordPod(p7.cpu, p7.cpuBytes, cm, /*withBlocks=*/false) && pairMatches(cm))
				{
					decoded = true;
				}
			}
			if (!decoded || !std::isfinite(cm.confidence) || !CameraLink::Usable(cm))
				return false;
			if (cm.smoothed && cm.smoothedParams.type != CameraModel::ModelType::None)
				cm.params = cm.smoothedParams;
			const Homography3x3 hNat = forward
				? ForwardStepHomographyFromCamera(cm, nativeAr)
				: StepHomographyFromCamera(cm, nativeAr);
			if (!hNat.valid)
				return false;
			outH = ScaleHomographyForRebase(hNat, scaleX, scaleY);
			return outH.valid;
		}


		void BuildTargetCellMasks(
			const TdHostFrameInput& in,
			int targetW,
			int targetH,
			int cellPx,
			ResampledCellMasks& out)
		{
			out = ResampledCellMasks{};
			if (targetW <= 0 || targetH <= 0 || cellPx <= 0)
				return;
			const int dstCW = (targetW + cellPx - 1) / cellPx;
			const int dstCH = (targetH + cellPx - 1) / cellPx;
			const size_t dstCells = static_cast<size_t>(dstCW) * static_cast<size_t>(dstCH);
			if (in.grid.cellsW == dstCW && in.grid.cellsH == dstCH)
			{
				out.facePtr = (in.hasFaceMask && in.faceMask.cells.size() == dstCells) ? &in.faceMask.cells : nullptr;
				out.focusChangePtr = (in.hasFocus && in.focusChange.cells.size() == dstCells) ? &in.focusChange.cells : nullptr;
				out.inFocusConfPtr = (in.hasFocus && in.inFocusConf.size() == dstCells) ? &in.inFocusConf : nullptr;
				out.fastObjPtr = (in.hasFastObjectMask && in.fastObjectMask.cells.size() == dstCells) ? &in.fastObjectMask.cells : nullptr;
				return;
			}
			if (!in.grid.Valid() || in.width <= 0 || in.height <= 0)
				return;
			const int srcCW = in.grid.cellsW;
			const int srcCH = in.grid.cellsH;
			const size_t srcCells = in.grid.Cells();
			const int srcCellPx = QualityPattern::kBlockGridCellEdge;
			const bool sliceActiveCrop = (in.activeWidth > 0 && in.activeHeight > 0) &&
				(targetW == in.activeWidth && targetH == in.activeHeight) &&
				(in.activeWidth != in.width || in.activeHeight != in.height);
			const double offX = sliceActiveCrop && std::isfinite(in.cropOriginX) ? static_cast<double>(in.cropOriginX) : 0.0;
			const double offY = sliceActiveCrop && std::isfinite(in.cropOriginY) ? static_cast<double>(in.cropOriginY) : 0.0;
			const double sx = sliceActiveCrop ? 1.0 : (static_cast<double>(in.width) / static_cast<double>(targetW));
			const double sy = sliceActiveCrop ? 1.0 : (static_cast<double>(in.height) / static_cast<double>(targetH));
			const bool doFace = in.hasFaceMask && in.faceMask.cells.size() == srcCells;
			const bool doFocus = in.hasFocus && in.focusChange.cells.size() == srcCells;
			const bool doConf = in.hasFocus && in.inFocusConf.size() == srcCells;
			const bool doFast = in.hasFastObjectMask && in.fastObjectMask.cells.size() == srcCells;
			if (!doFace && !doFocus && !doConf && !doFast)
				return;
			if (doFace) out.faceMask.assign(dstCells, uint8_t(0));
			if (doFocus) out.focusChange.assign(dstCells, uint8_t(0));
			if (doConf) out.inFocusConf.assign(dstCells, 1.0);
			if (doFast) out.fastObjectMask.assign(dstCells, uint8_t(0));
			for (int tcy = 0; tcy < dstCH; ++tcy)
			{
				const double py0 = offY + static_cast<double>(tcy * cellPx) * sy;
				const double py1 = offY + static_cast<double>((std::min)(targetH, (tcy + 1) * cellPx)) * sy;
				const int scy0 = (std::max)(0, (std::min)(srcCH - 1, static_cast<int>(std::floor(py0 / srcCellPx))));
				const int scy1 = (std::max)(scy0, (std::min)(srcCH - 1, static_cast<int>(std::floor((std::max)(py0, py1 - 1e-4) / srcCellPx))));
				for (int tcx = 0; tcx < dstCW; ++tcx)
				{
					const double px0 = offX + static_cast<double>(tcx * cellPx) * sx;
					const double px1 = offX + static_cast<double>((std::min)(targetW, (tcx + 1) * cellPx)) * sx;
					const int scx0 = (std::max)(0, (std::min)(srcCW - 1, static_cast<int>(std::floor(px0 / srcCellPx))));
					const int scx1 = (std::max)(scx0, (std::min)(srcCW - 1, static_cast<int>(std::floor((std::max)(px0, px1 - 1e-4) / srcCellPx))));
					const size_t di = static_cast<size_t>(tcy) * static_cast<size_t>(dstCW) + static_cast<size_t>(tcx);
					for (int scy = scy0; scy <= scy1; ++scy)
					{
						for (int scx = scx0; scx <= scx1; ++scx)
						{
							const size_t si = static_cast<size_t>(scy) * static_cast<size_t>(srcCW) + static_cast<size_t>(scx);
							if (doFace && in.faceMask.cells[si] > out.faceMask[di])
								out.faceMask[di] = in.faceMask.cells[si];
							if (doFocus && in.focusChange.cells[si] > out.focusChange[di])
								out.focusChange[di] = in.focusChange.cells[si];
							if (doConf && in.inFocusConf[si] < out.inFocusConf[di])
								out.inFocusConf[di] = in.inFocusConf[si];
							if (doFast && in.fastObjectMask.cells[si] > out.fastObjectMask[di])
								out.fastObjectMask[di] = in.fastObjectMask.cells[si];
						}
					}
				}
			}
			if (doFace) out.facePtr = &out.faceMask;
			if (doFocus) out.focusChangePtr = &out.focusChange;
			if (doConf) out.inFocusConfPtr = &out.inFocusConf;
			if (doFast) out.fastObjPtr = &out.fastObjectMask;
		}

		void PopulateFrameInputForSeq(
			const TdHostConnection::Frame& f,
			uint64_t targetSeq,
			ITdSharedProducts* products,
			bool faceWanted,
			StandInRegistry* standIns,
			TdHostFrameInput& outInput,
			size_t* outFastObjCells,
			std::string* outFocusNote,
			std::string* outFaceNote,
			bool* outCodingValid,
			QualityPattern::View* outQpView,
			bool* outQpCausal)
		{
			using VpUnit::CodingEvidence::SummaryEntry;
			outInput = TdHostFrameInput();
			const int planeW = (f.sourceWidth > 0) ? f.sourceWidth : f.width;
			const int planeH = (f.sourceHeight > 0) ? f.sourceHeight : f.height;
			outInput.seq = targetSeq;
			outInput.width = planeW;
			outInput.height = planeH;
			outInput.sourceWidth = planeW;
			outInput.sourceHeight = planeH;
			outInput.activeWidth = f.width;
			outInput.activeHeight = f.height;
			outInput.cropOriginX = std::isfinite(f.cropOriginX) ? f.cropOriginX : 0.0f;
			outInput.cropOriginY = std::isfinite(f.cropOriginY) ? f.cropOriginY : 0.0f;
			outInput.sceneCut = (targetSeq == f.seq) && f.sceneCut;
			outInput.grid = TdCellGrid::ForFrame(planeW, planeH);

			QualityPattern::Record rec;
			std::memset(&rec, 0, sizeof(rec));
			bool causal = false;
			const bool haveRec = products != nullptr && products->ReadP15(targetSeq, rec, causal);
			const QualityPattern::View view = QualityPattern::Read(haveRec ? &rec : nullptr, causal);
			outInput.role = FrameRoleInputFromView(view, standIns, haveRec ? &rec : nullptr);
			if (outQpView != nullptr) *outQpView = view;
			if (outQpCausal != nullptr) *outQpCausal = causal;

			SummaryEntry cur, prev1, prev2;
			const bool haveCur = products != nullptr && products->ReadP16(targetSeq, cur);
			bool havePrev1 = haveCur && targetSeq >= 1u && products->ReadP16(targetSeq - 1u, prev1);
			if (havePrev1 && prev1.epoch != cur.epoch)
			{
				havePrev1 = false;
				prev1 = SummaryEntry{};
			}
			bool havePrev2 = haveCur && targetSeq >= 2u && products->ReadP16(targetSeq - 2u, prev2);
			if (havePrev2 && prev2.epoch != cur.epoch)
			{
				havePrev2 = false;
				prev2 = SummaryEntry{};
			}
			const SharedCodingGridSource grid(haveCur ? &cur : nullptr, havePrev1 ? &prev1 : nullptr, havePrev2 ? &prev2 : nullptr);
			outInput.codingGrid = grid.Measure(nullptr, nullptr, nullptr, planeW, planeH, haveCur ? cur.sourceBits : 0, standIns);
			if (outCodingValid != nullptr) *outCodingValid = (haveCur && !cur.missing);
			const int effP16Bits = (haveCur && cur.sourceBits > 0) ? static_cast<int>(cur.sourceBits) : 10;
			double forensicStep10 = 1.0;
			if (haveRec && view.available && rec.seq == targetSeq)
			{
				const double q = static_cast<double>(rec.QuantStepCodes());
				if (std::isfinite(q) && q > 0.0)
					forensicStep10 = q;
			}
			outInput.forensicStep10 = forensicStep10;
			outInput.p16SourceBits = (haveCur && cur.sourceBits > 0) ? static_cast<int>(cur.sourceBits) : 0;
			const double baseLsbStep = DepthScale(effP16Bits) * (std::max)(1.0, forensicStep10);
			// F92: blockiness ratio (codingGrid.stepMean) is NOT a quantization step in code units.
			// Use only the measured forensic step prior until F158 supplies calibrated coding evidence ahead.
			if (forensicStep10 > 1.05)
			{
				outInput.hasStepPrior = true;
				outInput.estimatedStepDelta = baseLsbStep;
				if (standIns != nullptr)
					standIns->Clear(StandInKind::StepPriorDefault);
			}
			else
			{
				outInput.hasStepPrior = false;
				outInput.estimatedStepDelta = 0.0;
			}

			std::vector<uint8_t> faceBytes;
			FaceMask::View faceView;
			bool faceGridResolved = false;
			if (faceWanted && products != nullptr && products->ReadFace(targetSeq, faceBytes))
			{
				faceView.data = faceBytes.data();
				faceView.bytes = faceBytes.size();
				int faceRasterW = 0;
				int faceRasterH = 0;
				(void)products->ReadFaceRaster(targetSeq, faceRasterW, faceRasterH);
				if (faceRasterW > 0 && faceRasterH > 0)
				{
					faceGridResolved = ResolveFaceGrid(faceBytes, faceRasterW, faceRasterH, f.width, f.height, faceView.grid);
				}
				else
				{
					if (f.sourceWidth > 0 && f.sourceHeight > 0)
						faceGridResolved = ResolveFaceGrid(faceBytes, 0, 0, f.sourceWidth, f.sourceHeight, faceView.grid);
					if (!faceGridResolved)
						faceGridResolved = ResolveFaceGrid(faceBytes, 0, 0, f.width, f.height, faceView.grid);
				}
			}
			const bool fullPlaneGrid = (f.sourceWidth > 0 && f.sourceHeight > 0);
			const bool activeCropOffset = (f.width > 0 && f.height > 0) &&
				(f.width != planeW || f.height != planeH ||
				 (std::isfinite(f.cropOriginX) && f.cropOriginX > 0.0f) ||
				 (std::isfinite(f.cropOriginY) && f.cropOriginY > 0.0f));
			FaceMaskCellsResult face;
			if (fullPlaneGrid && faceGridResolved && faceView.grid.width == planeW && faceView.grid.height == planeH)
			{
				face = FaceMaskCellsFrom(faceView, outInput.grid, faceWanted, standIns);
			}
			else if (fullPlaneGrid && faceGridResolved && activeCropOffset &&
			         faceView.grid.width == f.width && faceView.grid.height == f.height)
			{
				face = OffsetCropLocalFaceMaskToFullPlane(
					faceView, outInput.grid, faceWanted, standIns, f.cropOriginX, f.cropOriginY, f.width, f.height);
			}
			else
			{
				face = FaceMaskCellsFrom(faceView, outInput.grid, faceWanted, standIns,
					f.cropOriginX, f.cropOriginY, f.width, f.height, f.sourceWidth, f.sourceHeight);
			}
			outInput.hasFaceMask = face.produced;
			outInput.faceMask = face.mask;
			if (outFaceNote != nullptr) *outFaceNote = face.note;

			std::vector<uint8_t> focusBytes;
			const bool haveFocus = products != nullptr && planeW > 0 && planeH > 0 && products->ReadFocus(targetSeq, focusBytes);
			int focusRasterW = 0;
			int focusRasterH = 0;
			if (haveFocus)
				(void)products->ReadFocusRaster(targetSeq, focusRasterW, focusRasterH);
			const FocusMap::Geometry geometry = haveFocus
				? ResolveFocusGeometry(focusBytes.size(), focusRasterW, focusRasterH, f.sourceWidth, f.sourceHeight,
					faceGridResolved ? &faceView.grid : nullptr, f.width, f.height)
				: FocusMap::Geometry::Make((std::max)(planeW, 0), (std::max)(planeH, 0));
			FocusCellsResult focus;
			if (fullPlaneGrid && haveFocus && geometry.width == planeW && geometry.height == planeH)
			{
				focus = FocusCellsFrom(geometry, focusBytes.data(), focusBytes.size(), outInput.grid, standIns);
			}
			else if (fullPlaneGrid && haveFocus && activeCropOffset &&
			         geometry.width == f.width && geometry.height == f.height)
			{
				focus = OffsetCropLocalFocusToFullPlane(
					geometry, focusBytes.data(), focusBytes.size(), outInput.grid, standIns,
					f.cropOriginX, f.cropOriginY, f.width, f.height);
			}
			else
			{
				focus = FocusCellsFrom(geometry, haveFocus ? focusBytes.data() : nullptr, haveFocus ? focusBytes.size() : 0,
					outInput.grid, standIns, f.cropOriginX, f.cropOriginY, f.width, f.height, f.sourceWidth, f.sourceHeight);
			}
			outInput.hasFocus = focus.produced;
			outInput.focusChange = focus.focusChange;
			outInput.inFocusConf = focus.inFocusConf;
			if (outFocusNote != nullptr) *outFocusNote = focus.note;

			size_t fastObjProtectedCells = 0;
			if (f.fastObjects != nullptr && f.fastObjects->hasFrame && f.fastObjects->count > 0u &&
				f.fastObjects->frameIndex == targetSeq && outInput.grid.Valid())
			{
				const float cropX = (!fullPlaneGrid && std::isfinite(f.cropOriginX)) ? f.cropOriginX : 0.0f;
				const float cropY = (!fullPlaneGrid && std::isfinite(f.cropOriginY)) ? f.cropOriginY : 0.0f;
				const float cellPxX = static_cast<float>(QualityPattern::kBlockGridCellEdge);
				const float cellPxY = static_cast<float>(QualityPattern::kBlockGridCellEdge);
				const float cellHalfDiag = 0.5f * std::hypot(cellPxX, cellPxY);
				const uint32_t trackCount = (std::min)(f.fastObjects->count, FastObjects::kMaxTracksHardCap);   // VPV-FALLBACK none: array bound
				CellMask foMask;
				for (uint32_t ti = 0; ti < trackCount; ++ti)
				{
					const FastObjects::FastObjectTrack& trk = f.fastObjects->tracks[ti];
					if (!FastObjects::IsProtectableTrack(trk))
						continue;
					if (!std::isfinite(trk.cx) || !std::isfinite(trk.cy) ||
						!std::isfinite(trk.radiusPx) || !std::isfinite(trk.posSigmaPx))
						continue;
					const bool hasCap = std::isfinite(trk.disocclusionCapsule.radiusPx) && trk.disocclusionCapsule.radiusPx > 0.0f &&
						std::isfinite(trk.disocclusionCapsule.x0) && std::isfinite(trk.disocclusionCapsule.y0) &&
						std::isfinite(trk.disocclusionCapsule.x1) && std::isfinite(trk.disocclusionCapsule.y1);
					if (trk.hasImpulse && (!std::isfinite(trk.impulseX) || !std::isfinite(trk.impulseY)))
						continue;
					if (foMask.cells.empty())
					{
						foMask.cellsW = outInput.grid.cellsW;
						foMask.cellsH = outInput.grid.cellsH;
						foMask.cells.assign(outInput.grid.Cells(), uint8_t(0));
					}
					const float d = 2.0f + 3.0f * (std::max)(trk.posSigmaPx, 0.0f) + cellHalfDiag;
					const float r = (std::max)(trk.radiusPx, 1.0f);
					const float capR = hasCap ? (std::max)(trk.disocclusionCapsule.radiusPx, r) : r;
					float minX = trk.cx - r - d;
					float maxX = trk.cx + r + d;
					float minY = trk.cy - r - d;
					float maxY = trk.cy + r + d;
					if (hasCap)
					{
						minX = (std::min)(minX, (std::min)(trk.disocclusionCapsule.x0, trk.disocclusionCapsule.x1) - capR - d);
						maxX = (std::max)(maxX, (std::max)(trk.disocclusionCapsule.x0, trk.disocclusionCapsule.x1) + capR + d);
						minY = (std::min)(minY, (std::min)(trk.disocclusionCapsule.y0, trk.disocclusionCapsule.y1) - capR - d);
						maxY = (std::max)(maxY, (std::max)(trk.disocclusionCapsule.y0, trk.disocclusionCapsule.y1) + capR + d);
					}
					if (trk.hasImpulse)
					{
						minX = (std::min)(minX, trk.impulseX - capR - d);
						maxX = (std::max)(maxX, trk.impulseX + capR + d);
						minY = (std::min)(minY, trk.impulseY - capR - d);
						maxY = (std::max)(maxY, trk.impulseY + capR + d);
						if (std::isfinite(trk.vx) && std::isfinite(trk.vy))
						{
							minX = (std::min)(minX, trk.cx + trk.vx - capR - d);
							maxX = (std::max)(maxX, trk.cx + trk.vx + capR + d);
							minY = (std::min)(minY, trk.cy + trk.vy - capR - d);
							maxY = (std::max)(maxY, trk.cy + trk.vy + capR + d);
						}
					}
					if (trk.hasBackVector && std::isfinite(trk.backVx) && std::isfinite(trk.backVy))
					{
						minX = (std::min)(minX, trk.cx - trk.backVx - r - d);
						maxX = (std::max)(maxX, trk.cx - trk.backVx + r + d);
						minY = (std::min)(minY, trk.cy - trk.backVy - r - d);
						maxY = (std::max)(maxY, trk.cy - trk.backVy + r + d);
					}
					if (std::isfinite(trk.streakLenPx) && trk.streakLenPx > r)
					{
						const float halfStrk = 0.5f * trk.streakLenPx;
						minX = (std::min)(minX, trk.cx - halfStrk - r - d);
						maxX = (std::max)(maxX, trk.cx + halfStrk + r + d);
						minY = (std::min)(minY, trk.cy - halfStrk - r - d);
						maxY = (std::max)(maxY, trk.cy + halfStrk + r + d);
					}
					if (trk.hasNextStreak && FastObjects::IsMeasuredValid(trk) &&
						std::isfinite(trk.vx) && std::isfinite(trk.vy))
					{
						const float halfNext = (std::isfinite(trk.nextStreakLenPx) && trk.nextStreakLenPx > r)
							? (0.5f * trk.nextStreakLenPx) : 0.0f;
						const float end1X = trk.cx + trk.vx;
						const float end1Y = trk.cy + trk.vy;
						minX = (std::min)(minX, end1X - halfNext - r - d);
						maxX = (std::max)(maxX, end1X + halfNext + r + d);
						minY = (std::min)(minY, end1Y - halfNext - r - d);
						maxY = (std::max)(maxY, end1Y + halfNext + r + d);
					}
					if (!trk.maskBox.Empty())
					{
						minX = (std::min)(minX, static_cast<float>(trk.maskBox.left) - d);
						maxX = (std::max)(maxX, static_cast<float>(trk.maskBox.right) + d);
						minY = (std::min)(minY, static_cast<float>(trk.maskBox.top) - d);
						maxY = (std::max)(maxY, static_cast<float>(trk.maskBox.bottom) + d);
					}
					const int cx0 = (std::max)(0, static_cast<int>(std::floor((minX - cropX) / cellPxX)));
					const int cy0 = (std::max)(0, static_cast<int>(std::floor((minY - cropY) / cellPxY)));
					const int cx1 = (std::min)(outInput.grid.cellsW - 1, static_cast<int>(std::floor((maxX - cropX) / cellPxX)));
					const int cy1 = (std::min)(outInput.grid.cellsH - 1, static_cast<int>(std::floor((maxY - cropY) / cellPxY)));
					for (int cy = cy0; cy <= cy1; ++cy)
					{
						const float py = cropY + (static_cast<float>(cy) + 0.5f) * cellPxY;
						for (int cx = cx0; cx <= cx1; ++cx)
						{
							const size_t idx = static_cast<size_t>(cy) * static_cast<size_t>(outInput.grid.cellsW) + static_cast<size_t>(cx);
							if (foMask.cells[idx] != 0u)
								continue;
							const float px = cropX + (static_cast<float>(cx) + 0.5f) * cellPxX;
							if (FastObjects::IsProtectedForTemporalDetail(*f.fastObjects, px, py, 2.0f + cellHalfDiag))
							{
								foMask.cells[idx] = 1u;
								++fastObjProtectedCells;
							}
						}
					}
				}
				if (fastObjProtectedCells > 0u)
				{
					outInput.hasFastObjectMask = true;
					outInput.fastObjectMask = std::move(foMask);
					if (standIns != nullptr)
						standIns->Engage(StandInKind::FastObjectMaskActive, "fast objects: protecting moving ball cells");
				}
			}
			if (outFastObjCells != nullptr)
				*outFastObjCells = fastObjProtectedCells;
		}

		// Late-carry output apply: out_plane_y = unclipped (recY * u_rec_code_scale + u_fade_keep * lcDelta) * u_code_unit.
		const char* const kShaderApplyLateCarryBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_W || p.y >= TD_BR_H)
    return;
float rawRec = texelFetch(in_rec_y, p, 0).r;
float recCode = rawRec * u_rec_code_scale;
float lcDelta = texelFetch(in_lc_delta, p, 0).r;
float safeDelta = ((floatBitsToUint(lcDelta) & 0x7F800000u) == 0x7F800000u) ? 0.0 : (lcDelta * clamp(u_fade_keep, 0.0, 1.0));
float outCode = recCode + safeDelta;
imageStore(out_plane_y, p, vec4(outCode * u_code_unit, 0.0, 0.0, 0.0));
)GLSL";

		// F2 Lazy LateCarry delta materializer: reconstructs prevDelta = (outY / u_out_cu) - (recY * u_rec_code_scale)
		// and post-repair prevClean = curClean + prevDelta ONLY if LateCarryH4 fires!
		const char* const kShaderMaterializeLazyLcDeltaBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_W || p.y >= TD_BR_H)
    return;
const float TD_NATIVE16_ZERO_NORM = 11520.0 / 65535.0;
float outCode = texelFetch(in_prev_out_y, p, 0).r / max(u_out_cu, 1e-12);
float rawRec = texelFetch(in_prev_rec_y, p, 0).r;
float recCode = rawRec * u_rec_code_scale;
float d = outCode - recCode;
float safeD = ((floatBitsToUint(d) & 0x7F800000u) == 0x7F800000u) ? 0.0 : d;
imageStore(out_prev_delta, p, vec4(safeD, 0.0, 0.0, 0.0));
#if defined(TD_BR_LC_SAME_REC_CLEAN) && TD_BR_LC_SAME_REC_CLEAN
float cleanCode = recCode;
#else
float rawClean = texelFetch(in_prev_clean_y, p, 0).r;
float cleanCode = (abs(u_clean_code_scale - 1.0) > 1e-5) ? ((rawClean - TD_NATIVE16_ZERO_NORM) * u_clean_code_scale) : rawClean;
#endif
float repClean = ((floatBitsToUint(cleanCode) & 0x7F800000u) == 0x7F800000u) ? 0.0 : (cleanCode + safeD);
imageStore(out_prev_clean, p, vec4(repClean, 0.0, 0.0, 0.0));
)GLSL";

		// PROD-04: 4-channel passthrough compute copy preserving all R/RG/RGBA channels into a blit_src-capable output plane.
		const char* const kShaderCopyPlaneBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_W || p.y >= TD_BR_H)
    return;
imageStore(out_plane, p, texelFetch(in_plane, p, 0));
)GLSL";

	std::vector<uint8_t> RemapCellMaskToTargetGrid(
		const std::vector<uint8_t>& activeMask,
		const TdCellGrid& activeGrid,
		int activeWidth,
		int activeHeight,
		float cropOriginX,
		float cropOriginY,
		int targetCellsW,
		int targetCellsH,
		int targetCellPx,
		double factorX,
		double factorY)
	{
		if (targetCellsW <= 0 || targetCellsH <= 0)
			return {};
		const size_t nTarget = static_cast<size_t>(targetCellsW) * static_cast<size_t>(targetCellsH);
		std::vector<uint8_t> out(nTarget, uint8_t(0));
		if (!activeGrid.Valid() || activeMask.size() != activeGrid.Cells() ||
			activeWidth <= 0 || activeHeight <= 0 || targetCellPx <= 0)
		{
			return out;
		}
		const double fx = (std::isfinite(factorX) && factorX > 1e-4) ? factorX : 1.0;
		const double fy = (std::isfinite(factorY) && factorY > 1e-4) ? factorY : 1.0;
		const double cxOff = std::isfinite(cropOriginX) ? static_cast<double>(cropOriginX) : 0.0;
		const double cyOff = std::isfinite(cropOriginY) ? static_cast<double>(cropOriginY) : 0.0;
		const double srcCellPx = static_cast<double>(QualityPattern::kBlockGridCellEdge);
		const bool downscaleBox = (fx < 1.0 - 1e-4) || (fy < 1.0 - 1e-4);
		for (int ty = 0; ty < targetCellsH; ++ty)
		{
			for (int tx = 0; tx < targetCellsW; ++tx)
			{
				const size_t tIdx = static_cast<size_t>(ty) * static_cast<size_t>(targetCellsW) + static_cast<size_t>(tx);
				if (!downscaleBox)
				{
					const double actX = ((static_cast<double>(tx) + 0.5) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double actY = ((static_cast<double>(ty) + 0.5) * static_cast<double>(targetCellPx)) / fy - cyOff;
					if (actX < 0.0 || actX >= static_cast<double>(activeWidth) ||
						actY < 0.0 || actY >= static_cast<double>(activeHeight))
					{
						continue;
					}
					const int ax = (std::max)(0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor(actX / srcCellPx))));
					const int ay = (std::max)(0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor(actY / srcCellPx))));
					out[tIdx] = activeMask[static_cast<size_t>(ay) * static_cast<size_t>(activeGrid.cellsW) + static_cast<size_t>(ax)];
				}
				else
				{
					const double bx0 = (static_cast<double>(tx) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double bx1 = (static_cast<double>(tx + 1) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double by0 = (static_cast<double>(ty) * static_cast<double>(targetCellPx)) / fy - cyOff;
					const double by1 = (static_cast<double>(ty + 1) * static_cast<double>(targetCellPx)) / fy - cyOff;
					const double ix0 = (std::max)(0.0, bx0);
					const double ix1 = (std::min)(static_cast<double>(activeWidth), bx1);
					const double iy0 = (std::max)(0.0, by0);
					const double iy1 = (std::min)(static_cast<double>(activeHeight), by1);
					if (!(ix1 > ix0 && iy1 > iy0))
						continue;
					const int ax0 = (std::max)(0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor(ix0 / srcCellPx))));
					const int ax1 = (std::max)(ax0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor((ix1 - 1e-6) / srcCellPx))));
					const int ay0 = (std::max)(0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor(iy0 / srcCellPx))));
					const int ay1 = (std::max)(ay0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor((iy1 - 1e-6) / srcCellPx))));
					uint8_t mv = 0u;
					for (int ay = ay0; ay <= ay1; ++ay)
						for (int ax = ax0; ax <= ax1; ++ax)
							mv = (std::max)(mv, activeMask[static_cast<size_t>(ay) * static_cast<size_t>(activeGrid.cellsW) + static_cast<size_t>(ax)]);
					out[tIdx] = mv;
				}
			}
		}
		return out;
	}

	std::vector<double> RemapFocusConfToTargetGrid(
		const std::vector<double>& activeConf,
		const TdCellGrid& activeGrid,
		int activeWidth,
		int activeHeight,
		float cropOriginX,
		float cropOriginY,
		int targetCellsW,
		int targetCellsH,
		int targetCellPx,
		double factorX,
		double factorY)
	{
		if (targetCellsW <= 0 || targetCellsH <= 0)
			return {};
		const size_t nTarget = static_cast<size_t>(targetCellsW) * static_cast<size_t>(targetCellsH);
		std::vector<double> out(nTarget, 1.0);
		if (!activeGrid.Valid() || activeConf.size() != activeGrid.Cells() ||
			activeWidth <= 0 || activeHeight <= 0 || targetCellPx <= 0)
		{
			return out;
		}
		const double fx = (std::isfinite(factorX) && factorX > 1e-4) ? factorX : 1.0;
		const double fy = (std::isfinite(factorY) && factorY > 1e-4) ? factorY : 1.0;
		const double cxOff = std::isfinite(cropOriginX) ? static_cast<double>(cropOriginX) : 0.0;
		const double cyOff = std::isfinite(cropOriginY) ? static_cast<double>(cropOriginY) : 0.0;
		const double srcCellPx = static_cast<double>(QualityPattern::kBlockGridCellEdge);
		const bool downscaleBox = (fx < 1.0 - 1e-4) || (fy < 1.0 - 1e-4);
		for (int ty = 0; ty < targetCellsH; ++ty)
		{
			for (int tx = 0; tx < targetCellsW; ++tx)
			{
				const size_t tIdx = static_cast<size_t>(ty) * static_cast<size_t>(targetCellsW) + static_cast<size_t>(tx);
				if (!downscaleBox)
				{
					const double actX = ((static_cast<double>(tx) + 0.5) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double actY = ((static_cast<double>(ty) + 0.5) * static_cast<double>(targetCellPx)) / fy - cyOff;
					if (actX < 0.0 || actX >= static_cast<double>(activeWidth) ||
						actY < 0.0 || actY >= static_cast<double>(activeHeight))
					{
						continue;
					}
					const int ax = (std::max)(0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor(actX / srcCellPx))));
					const int ay = (std::max)(0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor(actY / srcCellPx))));
					const double cv = activeConf[static_cast<size_t>(ay) * static_cast<size_t>(activeGrid.cellsW) + static_cast<size_t>(ax)];
					out[tIdx] = std::isfinite(cv) ? cv : 1.0;
				}
				else
				{
					const double bx0 = (static_cast<double>(tx) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double bx1 = (static_cast<double>(tx + 1) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double by0 = (static_cast<double>(ty) * static_cast<double>(targetCellPx)) / fy - cyOff;
					const double by1 = (static_cast<double>(ty + 1) * static_cast<double>(targetCellPx)) / fy - cyOff;
					const double ix0 = (std::max)(0.0, bx0);
					const double ix1 = (std::min)(static_cast<double>(activeWidth), bx1);
					const double iy0 = (std::max)(0.0, by0);
					const double iy1 = (std::min)(static_cast<double>(activeHeight), by1);
					if (!(ix1 > ix0 && iy1 > iy0))
						continue;
					const int ax0 = (std::max)(0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor(ix0 / srcCellPx))));
					const int ax1 = (std::max)(ax0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor((ix1 - 1e-6) / srcCellPx))));
					const int ay0 = (std::max)(0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor(iy0 / srcCellPx))));
					const int ay1 = (std::max)(ay0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor((iy1 - 1e-6) / srcCellPx))));
					double minConf = 1.0;
					for (int ay = ay0; ay <= ay1; ++ay)
					{
						for (int ax = ax0; ax <= ax1; ++ax)
						{
							const double cv = activeConf[static_cast<size_t>(ay) * static_cast<size_t>(activeGrid.cellsW) + static_cast<size_t>(ax)];
							if (std::isfinite(cv))
								minConf = (std::min)(minConf, cv);
						}
					}
					out[tIdx] = minConf;
				}
			}
		}
		return out;
	}


	bool SkeletonTdProducts::AcquireBytes(VpSkeleton::ProductId id, uint64_t seq, std::vector<uint8_t>& out, size_t minBytes,
		uint32_t* outWidth, uint32_t* outHeight)
	{
		if (demand_ == nullptr || host_ == nullptr)
			return false;
		const Vpv::Skeleton::FrameMemo fm = demand_->MemoFor(host_, seq);
		if (!fm.Valid())
			return false;
		const VpSkeleton::AcquireResult r =
			(fm.memo->HasOwnerFill(id, VpSkeleton::AcquireForm::Cpu) &&
			 !fm.memo->Released(seq) &&
			 fm.memo->IsAdmittedSeq(seq))
				? fm.memo->Acquire(id, seq, VpSkeleton::AcquireForm::Cpu)
				: fm.memo->TryReadPublishedCpu(id, seq);
		if (!r.Ok() || r.cpu == nullptr || r.cpuBytes < minBytes)
			return false;
		out.assign(r.cpu, r.cpu + r.cpuBytes);
		if (outWidth != nullptr)
			*outWidth = r.gpu.width;
		if (outHeight != nullptr)
			*outHeight = r.gpu.height;
		return true;
	}

	bool SkeletonTdProducts::ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal)
	{
		std::vector<uint8_t> bytes;
		causal = false;
		if (!AcquireBytes(VpSkeleton::kQualityPattern, seq, bytes, sizeof(QualityPattern::Record)))
		{
			causal = true;
			if (!AcquireBytes(VpSkeleton::kQualityPatternCausal, seq, bytes, sizeof(QualityPattern::Record)))
				return false;
		}
		std::memcpy(&rec, bytes.data(), sizeof(QualityPattern::Record));
		return true;
	}

	bool SkeletonTdProducts::ReadP16(uint64_t seq, VpUnit::CodingEvidence::SummaryEntry& entry)
	{
		if (host_ == nullptr || !VpUnit::CodingEvidence::SummaryRegistry::Instance().FindSeq(host_, seq, &entry))
			return false;
		if (demand_ != nullptr)
		{
			const Vpv::Skeleton::FrameMemo fm = demand_->MemoFor(host_, seq);
			if (fm.Valid() && entry.epoch != fm.memo->Epoch())
			{
				entry = VpUnit::CodingEvidence::SummaryEntry{};
				return false;
			}
		}
		return true;
	}

	bool SkeletonTdProducts::ReadFocus(uint64_t seq, std::vector<uint8_t>& bytes)
	{
		uint32_t w = 0;
		uint32_t h = 0;
		if (!AcquireBytes(VpSkeleton::kFocusMap, seq, bytes, size_t(FocusMap::kBytesPerBlock), &w, &h))
			return false;
		lastFocusSeq_ = seq;
		lastFocusW_ = static_cast<int>(w);
		lastFocusH_ = static_cast<int>(h);
		return true;
	}

	bool SkeletonTdProducts::ReadFocusRaster(uint64_t seq, int& width, int& height)
	{
		if (lastFocusSeq_ != seq || lastFocusW_ <= 0 || lastFocusH_ <= 0)
			return false;
		width = lastFocusW_;
		height = lastFocusH_;
		return true;
	}

	bool SkeletonTdProducts::ReadFace(uint64_t seq, std::vector<uint8_t>& bytes)
	{
		uint32_t w = 0;
		uint32_t h = 0;
		if (!AcquireBytes(VpSkeleton::kFaceMask, seq, bytes, FaceMask::kFixedBytes, &w, &h))
			return false;
		lastFaceSeq_ = seq;
		lastFaceW_ = static_cast<int>(w);
		lastFaceH_ = static_cast<int>(h);
		return true;
	}

	bool SkeletonTdProducts::ReadFaceRaster(uint64_t seq, int& width, int& height)
	{
		if (lastFaceSeq_ != seq || lastFaceW_ <= 0 || lastFaceH_ <= 0)
			return false;
		width = lastFaceW_;
		height = lastFaceH_;
		return true;
	}

} // namespace TdV2
