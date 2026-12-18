// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/AlphaSourceCropPolicy.h>

#include <cmath>

// Output columns and rows the display cannot show cleanly (for example a
// colour-cast light-engine edge). The picture is laid out inside what remains;
// the blanked strips stay part of the cleared black matte. Insets are output
// pixels before the lens, like screen_edge_padding.
namespace EdgeBlanking
{
    constexpr int MAX_INSET_PIXELS = 4000;

    struct Insets
    {
        int left = 0;
        int top = 0;
        int right = 0;
        int bottom = 0;
    };

    inline bool Any(const Insets& insets)
    {
        return insets.left > 0 || insets.top > 0 ||
            insets.right > 0 || insets.bottom > 0;
    }

    inline bool operator==(const Insets& a, const Insets& b)
    {
        return a.left == b.left && a.top == b.top &&
            a.right == b.right && a.bottom == b.bottom;
    }

    inline bool operator!=(const Insets& a, const Insets& b) { return !(a == b); }

    struct Result
    {
        AlphaSourceCrop::PresentationRect rect;
        bool applied = false;
        // Insets that would leave less than half of either axis are ignored so
        // a mistyped value can never shrink the picture to nothing.
        bool rejected = false;
    };

    inline Result Apply(const AlphaSourceCrop::PresentationRect& available,
        const Insets& insets)
    {
        Result result;
        result.rect = available;
        if (!Any(insets) || insets.left < 0 || insets.top < 0 ||
            insets.right < 0 || insets.bottom < 0)
            return result;
        if (!std::isfinite(available.left) || !std::isfinite(available.top) ||
            !std::isfinite(available.right) || !std::isfinite(available.bottom))
        {
            result.rejected = true;
            return result;
        }
        const double width = available.right - available.left;
        const double height = available.bottom - available.top;
        const double remainingWidth = width - insets.left - insets.right;
        const double remainingHeight = height - insets.top - insets.bottom;
        if (!(width > 0.0) || !(height > 0.0) ||
            !(remainingWidth >= width * 0.5) || !(remainingHeight >= height * 0.5))
        {
            result.rejected = true;
            return result;
        }
        result.rect.left += insets.left;
        result.rect.top += insets.top;
        result.rect.right -= insets.right;
        result.rect.bottom -= insets.bottom;
        result.applied = true;
        return result;
    }

    inline double BlankedAspect(double width, double height, const Insets& insets)
    {
        const Result blanked = Apply({ 0.0, 0.0, width, height }, insets);
        const double h = blanked.rect.bottom - blanked.rect.top;
        return h > 0.0 ? (blanked.rect.right - blanked.rect.left) / h : 0.0;
    }

    // Fits an already aspect-fitted picture rectangle cleanly inside the blanked
    // lit panel area while preserving picture aspect ratio and alignment fraction.
    // Returns picture unchanged when insets are zero, negative, or rejected.
    inline AlphaSourceCrop::PresentationRect FitPictureIntoLitArea(
        const AlphaSourceCrop::PresentationRect& picture,
        const AlphaSourceCrop::PresentationRect& panel,
        const Insets& insets,
        Result* outLitResult = nullptr)
    {
        const Result lit = Apply(panel, insets);
        if (outLitResult)
            *outLitResult = lit;
        if (!lit.applied)
            return picture;
        const double picW = picture.right - picture.left;
        const double picH = picture.bottom - picture.top;
        const double litW = lit.rect.right - lit.rect.left;
        const double litH = lit.rect.bottom - lit.rect.top;
        if (!(picW > 0.0) || !(picH > 0.0) || !(litW > 0.0) || !(litH > 0.0))
        {
            if (outLitResult)
                outLitResult->applied = false;
            return picture;
        }
        const double scaleW = litW / picW;
        const double scaleH = litH / picH;
        const double scale = (scaleW < scaleH) ? scaleW : scaleH;
        const double fitScale = (scale < 1.0) ? scale : 1.0;
        const double newW = picW * fitScale;
        const double newH = picH * fitScale;
        const double panelW = panel.right - panel.left;
        const double panelH = panel.bottom - panel.top;
        const double slackX = panelW - picW;
        const double slackY = panelH - picH;
        const double rawFracX = (slackX > 1e-6) ? ((picture.left - panel.left) / slackX) : 0.5;
        const double rawFracY = (slackY > 1e-6) ? ((picture.top - panel.top) / slackY) : 0.5;
        const double fracX = (rawFracX < 0.0) ? 0.0 : ((rawFracX > 1.0) ? 1.0 : rawFracX);
        const double fracY = (rawFracY < 0.0) ? 0.0 : ((rawFracY > 1.0) ? 1.0 : rawFracY);
        const double x0 = lit.rect.left + (litW - newW) * fracX;
        const double y0 = lit.rect.top + (litH - newH) * fracY;
        const double x1 = (x0 + newW <= lit.rect.right) ? (x0 + newW) : lit.rect.right;
        const double y1 = (y0 + newH <= lit.rect.bottom) ? (y0 + newH) : lit.rect.bottom;
        return { x0, y0, x1, y1 };
    }
}
