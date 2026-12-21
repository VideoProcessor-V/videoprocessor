// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure-CPU edge-blanking inset struct shared by EdgeBlanking.h and VpvRendererFields.h
// without pulling in AlphaSourceCropPolicy.h / Windows.h / atlstr.h. Pure C++14.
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
}
