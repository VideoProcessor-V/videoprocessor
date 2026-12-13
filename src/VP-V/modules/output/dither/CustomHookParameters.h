// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// output.dither / //!PARAM access on a parsed libplacebo hook (namespace CustomHookChain). MFC-free: it needs only
// libplacebo's custom.h and the standard library, so a translation unit without MFC (the Beta test host, through
// DitherNeedGpu.h's HookGuard) uses the same code as the renderer. CustomHookChain.h includes this header, so every
// includer of the chain still sees these functions. The bodies were moved here verbatim from CustomHookChain.cpp
// (GRANT #11b, TQ-CD-M6); no behaviour change.
#pragma once

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#if defined(_MSC_VER)
#include <locale.h>
#endif

#include <libplacebo/shaders/custom.h>

namespace CustomHookChain
{
    namespace HookParameterDetail
    {
        inline bool IsAsciiSpace(char c)
        {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
        }

#if defined(_MSC_VER)
        inline _locale_t ClassicLocale()
        {
            static const _locale_t cLocale = _create_locale(LC_NUMERIC, "C");
            return cLocale;
        }
#endif

        inline bool ParseNumberRange(const char* begin, const char* end, double& value)
        {
            if (!begin || !end) return false;
            while (begin < end && IsAsciiSpace(*begin)) ++begin;
            while (end > begin && IsAsciiSpace(*(end - 1))) --end;
            if (begin >= end) return false;

            const char* scan = begin;
            if (*scan == '+' || *scan == '-') ++scan;
            if (end - scan >= 2 && scan[0] == '0' && (scan[1] == 'x' || scan[1] == 'X'))
                return false;
            for (const char* p = begin; p < end; ++p)
                if (IsAsciiSpace(*p) || *p == ',')
                    return false;

#if defined(_MSC_VER)
            const size_t len = static_cast<size_t>(end - begin);
            char stackBuf[128];
            std::string heapBuf;
            const char* cstr = nullptr;
            if (*end == '\0')
            {
                cstr = begin;
            }
            else if (len < sizeof(stackBuf))
            {
                std::memcpy(stackBuf, begin, len);
                stackBuf[len] = '\0';
                cstr = stackBuf;
            }
            else
            {
                heapBuf.assign(begin, len);
                cstr = heapBuf.c_str();
            }
            char* parsedEnd = nullptr;
            const _locale_t loc = ClassicLocale();
            const double parsed = loc ? _strtod_l(cstr, &parsedEnd, loc) : std::strtod(cstr, &parsedEnd);
            if (!parsedEnd || static_cast<size_t>(parsedEnd - cstr) != len || !std::isfinite(parsed))
                return false;
            value = parsed;
            return true;
#else
            std::istringstream in(std::string(begin, static_cast<size_t>(end - begin)));
            in.imbue(std::locale::classic());
            double parsed = 0.0;
            in >> parsed;
            if (in.fail() || !in.eof() || !std::isfinite(parsed))
                return false;
            value = parsed;
            return true;
#endif
        }

        inline bool ParseNumber(const std::string& text, double& value)
        {
            return ParseNumberRange(text.data(), text.data() + text.size(), value);
        }

        inline void FormatNumberToBuffer(char* buffer, size_t bufferSize, double value, int precision = 6)
        {
            if (!buffer || bufferSize == 0) return;
            buffer[0] = '\0';
            if (!std::isfinite(value))
            {
                std::snprintf(buffer, bufferSize, "%s", std::isnan(value) ? "nan" : (value < 0.0 ? "-inf" : "inf"));
                return;
            }
            if (value == 0.0) value = 0.0;
            const int prec = precision > 0 ? precision : 6;
#if defined(_MSC_VER)
            const _locale_t loc = ClassicLocale();
            if (loc)
            {
                _snprintf_s_l(buffer, bufferSize, _TRUNCATE, "%.*g", loc, prec, value);
                return;
            }
#endif
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out.precision(prec);
            out << value;
            const std::string s = out.str();
            const size_t n = (std::min)(s.size(), bufferSize - 1);
            std::memcpy(buffer, s.data(), n);
            buffer[n] = '\0';
        }

        inline std::string FormatNumber(double value, int precision = 6)
        {
            char buffer[64];
            FormatNumberToBuffer(buffer, sizeof(buffer), value, precision);
            return std::string(buffer);
        }

        template<class T>
        T Bounded(T value, T low, T high)
        {
            return high < low ? low : (std::max)(low, (std::min)(value, high));
        }

        inline int ClampRoundSint(double value, int minVal, int maxVal)
        {
            if (maxVal < minVal) return minVal;
            const double clamped = Bounded(value,
                static_cast<double>(minVal),
                static_cast<double>(maxVal));
            return static_cast<int>(Bounded(std::llround(clamped),
                static_cast<long long>(minVal),
                static_cast<long long>(maxVal)));
        }

        inline unsigned ClampRoundUint(double value, unsigned minVal, unsigned maxVal)
        {
            if (maxVal < minVal) return minVal;
            const double clamped = Bounded((std::max)(value, 0.0),
                static_cast<double>(minVal),
                static_cast<double>(maxVal));
            return static_cast<unsigned>(Bounded(std::llround(clamped),
                static_cast<long long>(minVal),
                static_cast<long long>(maxVal)));
        }
    }

    // Sets //!PARAM values from rule parameters by name, clamped to the
    // parameter's declared range. Returns the names that were applied.
    inline std::vector<std::string> ApplyHookParameters(const pl_hook* hook,
        const std::map<std::string, std::string>& parameters)
    {
        using HookParameterDetail::Bounded;
        using HookParameterDetail::ClampRoundSint;
        using HookParameterDetail::ClampRoundUint;
        using HookParameterDetail::ParseNumber;
        std::vector<std::string> applied;
        if (!hook) return applied;
        for (int i = 0; i < hook->num_parameters; ++i)
        {
            const pl_hook_par& parameter = hook->parameters[i];
            if (!parameter.name || !parameter.data) continue;
            const auto configured = parameters.find(parameter.name);
            double value = 0.0;
            if (configured == parameters.end() || !ParseNumber(configured->second, value))
                continue;
            switch (parameter.type)
            {
            case PL_VAR_FLOAT:
                parameter.data->f = static_cast<float>(Bounded(value,
                    static_cast<double>(parameter.minimum.f),
                    static_cast<double>(parameter.maximum.f)));
                break;
            case PL_VAR_SINT:
                parameter.data->i = ClampRoundSint(value, parameter.minimum.i, parameter.maximum.i);
                break;
            case PL_VAR_UINT:
                parameter.data->u = ClampRoundUint(value, parameter.minimum.u, parameter.maximum.u);
                break;
            default:
                continue;
            }
            applied.push_back(parameter.name);
        }
        return applied;
    }

    // Sets one //!PARAM by name, clamped to its range, without reparsing (the
    // per-frame pattern NLS uses for stretch_ratio). False if it is absent.
    inline bool SetHookParameter(const pl_hook* hook, const char* name, double value)
    {
        using HookParameterDetail::Bounded;
        using HookParameterDetail::ClampRoundSint;
        using HookParameterDetail::ClampRoundUint;
        using HookParameterDetail::FormatNumberToBuffer;
        using HookParameterDetail::ParseNumberRange;
        if (!hook || !name || !std::isfinite(value)) return false;   // GEM-029: checked first, before any text round trip
        if (value != std::floor(value) || std::fabs(value) >= 1e9)
        {
            // GEM-225 / V7: finite non-integral or large values assign PL_VAR_FLOAT via stack-buffer
            // classic-"C" "%.9g" + ParseNumberRange + Bounded (zero locale drift vs text path).
            char text[64];
            FormatNumberToBuffer(text, sizeof(text), value, 9);
            double parsed = 0.0;
            const bool parsedOk = ParseNumberRange(text, text + std::strlen(text), parsed);
            bool applied = false;
            bool needsText = false;
            for (int i = 0; i < hook->num_parameters; ++i)
            {
                const pl_hook_par& parameter = hook->parameters[i];
                if (!parameter.name || !parameter.data || std::strcmp(parameter.name, name) != 0)
                    continue;
                if (parameter.type == PL_VAR_FLOAT)
                {
                    if (!parsedOk) continue;
                    const float next = static_cast<float>(Bounded(parsed,
                        static_cast<double>(parameter.minimum.f),
                        static_cast<double>(parameter.maximum.f)));
                    if (parameter.data->f != next) parameter.data->f = next;
                    applied = true;
                }
                else
                    needsText = true;
            }
            if (needsText)
            {
                applied = !ApplyHookParameters(hook, { { name, text } }).empty() || applied;
            }
            return applied;
        }
        // Integral and below 1e9: the "%.9g" text parses back to exactly this value.
        bool applied = false;
        for (int i = 0; i < hook->num_parameters; ++i)
        {
            const pl_hook_par& parameter = hook->parameters[i];
            if (!parameter.name || !parameter.data || std::strcmp(parameter.name, name) != 0)
                continue;
            switch (parameter.type)
            {
            case PL_VAR_FLOAT:
            {
                const float next = static_cast<float>(Bounded(value,
                    static_cast<double>(parameter.minimum.f),
                    static_cast<double>(parameter.maximum.f)));
                if (parameter.data->f != next) parameter.data->f = next;
                break;
            }
            case PL_VAR_SINT:
            {
                const int next = ClampRoundSint(value, parameter.minimum.i, parameter.maximum.i);
                if (parameter.data->i != next) parameter.data->i = next;
                break;
            }
            case PL_VAR_UINT:
            {
                const unsigned next = ClampRoundUint(value, parameter.minimum.u, parameter.maximum.u);
                if (parameter.data->u != next) parameter.data->u = next;
                break;
            }
            default:
                continue;
            }
            applied = true;
        }
        return applied;
    }

    inline bool HooksOutput(const pl_hook* hook)
    {
        return hook && (hook->stages & PL_HOOK_OUTPUT) != 0;
    }
}
