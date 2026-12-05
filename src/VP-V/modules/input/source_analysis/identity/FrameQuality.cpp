// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line body of SourceIdentity::FrameQuality (see FrameQuality.h): the CPU kBandMemo acquire for a tile, moved unchanged
// out of the U7 translation unit (CutFadeJudge.cpp, IB-5). Built in VideoProcessor-Lib without the precompiled header.
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/source_analysis/identity/FrameQuality.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <cstring>
#include <string>
#include <vector>

namespace SourceIdentity
{
namespace FrameQuality
{
namespace detail
{
bool TryAcquireTileBands(VpSkeleton::SkeletonMemo* memo, uint64_t seq, int T, const TileOrigin& origin,
                         std::vector<float>& g1, std::vector<float>& g2, std::string& fallbackWhy)
{
    if (memo == nullptr || seq == 0u || T <= 0)
    {
        fallbackWhy = memo == nullptr ? "no skeleton memo bound" : "frame sequence 0 (unkeyed)";
        return false;
    }
    const uint32_t uT = static_cast<uint32_t>(T);
    const bool hasFrame = origin.HasFrame();
    if (hasFrame)
    {
        if (uint64_t(origin.x) + uint64_t(uT) > uint64_t(origin.frameW)
            || uint64_t(origin.y) + uint64_t(uT) > uint64_t(origin.frameH))
        {
            fallbackWhy = "tile rect outside full-frame dimensions";
            return false;
        }
    }
    else if (origin.x != 0u || origin.y != 0u)
    {
        fallbackWhy = "non-zero tile origin requires full-frame dimensions";
        return false;
    }
    const size_t n = static_cast<size_t>(T) * static_cast<size_t>(T);
    auto acquireOne = [&](double sigmaPx, std::vector<float>& dst) -> bool {
        VpUnit::BandMemo::BandKey key;
        key.resolution = VpUnit::BandMemo::Stage::Full;
        if (hasFrame)
        {
            key.width = origin.frameW;
            key.height = origin.frameH;
            key.cropX = origin.x;
            key.cropY = origin.y;
            key.cropW = uT;
            key.cropH = uT;
        }
        else
        {
            key.width = uT;
            key.height = uT;
        }
        key.sigmaPx = sigmaPx;
        key.law = VpUnit::BandMemo::Law::Taps;
        key.edge = VpUnit::BandFromBase::EdgeMode::Reflect;
        key.factor = 3.0;
        key.minOne = false;
        key.eps = 0.0;
        const VpSkeleton::AcquireResult res = memo->Acquire(
            VpSkeleton::kBandMemo, seq, VpSkeleton::AcquireForm::Cpu, VpUnit::BandMemo::ToVariant(key));
        if (res.Ok() && res.cpu != nullptr && res.cpuBytes == n * sizeof(float))
        {
            dst.resize(n);
            std::memcpy(dst.data(), res.cpu, res.cpuBytes);
            for (size_t i = 0; i < n; ++i)
                dst[i] *= 255.0f;
            return true;
        }
        const std::string detailMsg = memo->LastCause(VpSkeleton::kBandMemo);
        fallbackWhy = std::string("kBandMemo CPU unavailable (") + VpSkeleton::Token(res.cause)
            + (detailMsg.empty() ? ")" : ": " + detailMsg + ")");
        return false;
    };
    return acquireOne(1.0, g1) && acquireOne(2.0, g2);
}
} // namespace detail
bool TileOrigin::HasFrame() const { return frameW > 0u && frameH > 0u; }
} // namespace FrameQuality
} // namespace SourceIdentity
