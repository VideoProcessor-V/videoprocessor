// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <VP-V/modules/output/dither/DitherNeed.h>

namespace DitherNeed
{
	std::string StatusOf(bool enabled, unsigned missingMask, bool needed, size_t raised, size_t total)
	{
		if (!enabled) return "dither need: off";
		if (missingMask)
			return "dither need: unavailable (" + MissingText(missingMask) + "); sigma-delta at its base amplitude";
		if (!needed) return "dither need: not needed (link step invisible)";
		if (total == 0) return "dither need: on";   // the GPU form does not read the map back
		return "dither need: on (" + std::to_string(raised) + " of " + std::to_string(total) + " blocks raised)";
	}

	namespace detail
	{
		namespace
		{
			template <class T>
			void UpdateStateImpl(const FrameArgs& a, const std::vector<BlockInT<T>>& blocks,
				const MotionAdvection* motion, bool reset, std::vector<T>& e)
			{
				const size_t n = a.grid.Count();
				const T q = T(QOut(a.colorBits));
				const T alpha = T(AlphaFor(a.dtSeconds, a.params.tauSeconds));
				const T dead = T(a.params.deadband);
				if (reset)
					e.assign(n, T(0));
				const bool haveField = motion != nullptr && motion->fieldVx != nullptr && motion->fieldVy != nullptr &&
					motion->fieldTrust != nullptr && motion->fieldW > 0 && motion->fieldH > 0 &&
					std::isfinite(motion->fieldPitchX) && std::isfinite(motion->fieldPitchY) &&
					motion->fieldPitchX > 0.0f && motion->fieldPitchY > 0.0f && std::isfinite(motion->motionScale);
				double hInv[9] = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
				const bool haveH = motion != nullptr && motion->hasHomography &&
					InvertHomography3x3(motion->homography, hInv);
				const bool advect = !reset && (haveField || haveH) && a.grid.gw > 0 && a.grid.gh > 0 && a.grid.B > 0;
				std::vector<T> prevState;
				if (advect)
					prevState = e;
				for (size_t i = 0; i < n; ++i)
				{
					const BlockInT<T>& b = blocks[i];
					T target = TargetBlock<T>(a.params, b.N, b.V, b.Sout, b.banding, b.inPicture, b.overlay, q);
					if (!std::isfinite(static_cast<double>(target))) target = T(0);
					if (reset)
					{
						e[i] = target;
						continue;
					}
					T prev = advect ? prevState[i] : e[i];
					bool borderReveal = false;
					if (advect)
					{
						const int bx = static_cast<int>(i % static_cast<size_t>(a.grid.gw));
						const int by = static_cast<int>(i / static_cast<size_t>(a.grid.gw));
						const T cpx = (T(bx) + T(0.5)) * T(a.grid.B);
						const T cpy = (T(by) + T(0.5)) * T(a.grid.B);
						T prevPxX = T(0), prevPxY = T(0);
						bool havePrev = false;
						if (haveField)
						{
							const int mx = (std::min)((std::max)(static_cast<int>(std::floor(cpx / T(motion->fieldPitchX))), 0), motion->fieldW - 1);
							const int my = (std::min)((std::max)(static_cast<int>(std::floor(cpy / T(motion->fieldPitchY))), 0), motion->fieldH - 1);
							const size_t mi = static_cast<size_t>(my) * static_cast<size_t>(motion->fieldW) + static_cast<size_t>(mx);
							if (std::isfinite(motion->fieldTrust[mi]) && motion->fieldTrust[mi] > 0.5f)
							{
								const T vx = T(motion->fieldVx[mi]) * T(motion->motionScale);
								const T vy = T(motion->fieldVy[mi]) * T(motion->motionScale);
								const T candPxX = cpx - vx;
								const T candPxY = cpy - vy;
								if (std::isfinite(static_cast<double>(vx)) && std::isfinite(static_cast<double>(vy)) &&
									std::isfinite(static_cast<double>(candPxX)) && std::isfinite(static_cast<double>(candPxY)))
								{
									prevPxX = candPxX;
									prevPxY = candPxY;
									havePrev = true;
								}
							}
						}
						if (!havePrev && haveH)
						{
							// Exact backward map prev = H^{-1}(cp) for translation, zoom, rotation, and perspective.
							const T hx = T(hInv[0]) * cpx + T(hInv[1]) * cpy + T(hInv[2]);
							const T hy = T(hInv[3]) * cpx + T(hInv[4]) * cpy + T(hInv[5]);
							const T hw = T(hInv[6]) * cpx + T(hInv[7]) * cpy + T(hInv[8]);
							if (std::isfinite(static_cast<double>(hw)) && hw > T(1e-6))
							{
								const T candPxX = hx / hw;
								const T candPxY = hy / hw;
								if (std::isfinite(static_cast<double>(candPxX)) && std::isfinite(static_cast<double>(candPxY)))
								{
									prevPxX = candPxX;
									prevPxY = candPxY;
									havePrev = true;
								}
								else
								{
									borderReveal = true;
								}
							}
							else
							{
								borderReveal = true;
							}
						}
						if (havePrev)
						{
							const T pbx = prevPxX / T(a.grid.B) - T(0.5);
							const T pby = prevPxY / T(a.grid.B) - T(0.5);
							if (pbx >= T(-0.5) && pbx <= T(a.grid.gw) - T(0.5) &&
								pby >= T(-0.5) && pby <= T(a.grid.gh) - T(0.5))
							{
								const int sx = (std::min)((std::max)(static_cast<int>(std::floor(pbx + T(0.5))), 0), a.grid.gw - 1);
								const int sy = (std::min)((std::max)(static_cast<int>(std::floor(pby + T(0.5))), 0), a.grid.gh - 1);
								if (!blocks[static_cast<size_t>(sy) * a.grid.gw + sx].inPicture)
								{
									borderReveal = true;
								}
								else
								{
									const T fx0 = std::floor(pbx), fy0 = std::floor(pby);
									const T fx = pbx - fx0, fy = pby - fy0;
									const int x0 = static_cast<int>(fx0), y0 = static_cast<int>(fy0);
									const int i0 = (std::min)((std::max)(x0, 0), a.grid.gw - 1);
									const int i1 = (std::min)((std::max)(x0 + 1, 0), a.grid.gw - 1);
									const int j0 = (std::min)((std::max)(y0, 0), a.grid.gh - 1);
									const int j1 = (std::min)((std::max)(y0 + 1, 0), a.grid.gh - 1);
									const size_t srcIdx = static_cast<size_t>(sy) * a.grid.gw + sx;
									const T fallback = prevState[srcIdx];
									auto tapPrev = [&](int tx, int ty) -> T {
										const size_t idx = static_cast<size_t>(ty) * a.grid.gw + tx;
										return blocks[idx].inPicture ? prevState[idx] : fallback;
									};
									const T v00 = tapPrev(i0, j0);
									const T v10 = tapPrev(i1, j0);
									const T v01 = tapPrev(i0, j1);
									const T v11 = tapPrev(i1, j1);
									const T top = v00 + (v10 - v00) * fx;
									const T bot = v01 + (v11 - v01) * fx;
									prev = top + (bot - top) * fy;
								}
							}
							else
							{
								borderReveal = true;
							}
						}
					}
					if (!std::isfinite(static_cast<double>(prev))) borderReveal = true;
					if (borderReveal)
					{
						e[i] = target;
						continue;
					}
					const T diff = target - prev;
					e[i] = prev;
					if ((diff < T(0) ? -diff : diff) <= dead)
						continue;
					e[i] = prev + alpha * diff;
				}
			}
		}

		void UpdateState(const FrameArgs& a, const std::vector<BlockInT<double>>& blocks,
			const MotionAdvection* motion, bool reset, std::vector<double>& e)
		{
			UpdateStateImpl<double>(a, blocks, motion, reset, e);
		}

		void UpdateState(const FrameArgs& a, const std::vector<BlockInT<float>>& blocks,
			const MotionAdvection* motion, bool reset, std::vector<float>& e)
		{
			UpdateStateImpl<float>(a, blocks, motion, reset, e);
		}
	}
}
