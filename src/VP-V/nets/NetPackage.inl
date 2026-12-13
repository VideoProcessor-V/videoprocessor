// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Template part of NetPackage.h (the RPN size evaluator and shared GLSL token helpers). Mirrors
// libplacebo's eval_shexpr (src/shaders/custom_mpv.c): float stack; + - * / % > < = and unary !;
// NAME.w / NAME.h (also .width / .height); the result rounded with roundf (half away from zero).

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

namespace VpNets
{
	namespace Detail
	{
		inline bool ParseDoubleClassic(const std::string& s, double& out)
		{
			if (s.empty()) return false;
			std::istringstream in(s);
			in.imbue(std::locale::classic());
			double v = 0.0;
			if (!(in >> v) || !std::isfinite(v)) return false;
			char trailing = 0;
			if (in >> trailing) return false;
			out = v;
			return true;
		}

		inline bool ParseFloatClassic(const std::string& s, float& out)
		{
			double v = 0.0;
			if (!ParseDoubleClassic(s, v)) return false;
			const float f = static_cast<float>(v);
			if (!std::isfinite(f)) return false;
			out = f;
			return true;
		}

		inline bool IsIdentChar(char c)
		{
			const unsigned char u = static_cast<unsigned char>(c);
			return std::isalnum(u) != 0 || c == '_';
		}

		inline std::string StripGlslComments(const std::string& src)
		{
			std::string out;
			out.reserve(src.size());
			size_t i = 0;
			while (i < src.size())
			{
				if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/')
				{
					while (i < src.size() && src[i] != '\n') ++i;
					continue;
				}
				if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*')
				{
					out.push_back(' ');
					i += 2;
					while (i < src.size() && !(i + 1 < src.size() && src[i] == '*' && src[i + 1] == '/'))
					{
						if (src[i] == '\n') out.push_back('\n');
						++i;
					}
					if (i + 1 < src.size()) i += 2;
					continue;
				}
				out.push_back(src[i]);
				++i;
			}
			return out;
		}

		inline bool ContainsGlslIdent(const std::string& strippedBody, const std::string& ident)
		{
			if (ident.empty()) return false;
			size_t pos = 0;
			while ((pos = strippedBody.find(ident, pos)) != std::string::npos)
			{
				const bool leftOk = (pos == 0) || (!IsIdentChar(strippedBody[pos - 1]) && strippedBody[pos - 1] != '.');
				const size_t end = pos + ident.size();
				const bool rightOk = (end == strippedBody.size()) || !IsIdentChar(strippedBody[end]);
				if (leftOk && rightOk)
					return true;
				pos = end;
			}
			return false;
		}

		inline std::string TrimWs(const std::string& s)
		{
			size_t a = 0, b = s.size();
			while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
			while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
			return s.substr(a, b - a);
		}

		inline bool IsZeroScalarLiteral(const std::string& raw)
		{
			std::string t = TrimWs(raw);
			if (t.empty()) return false;
			if (t.back() == 'f' || t.back() == 'F' || t.back() == 'u' || t.back() == 'U')
				t.pop_back();
			double v = 1.0;
			return ParseDoubleClassic(t, v) && v == 0.0;
		}

		inline bool IsZeroVec2OffsetArg(const std::string& rawArg)
		{
			std::string t = TrimWs(rawArg);
			while (t.size() >= 2 && t.front() == '(' && t.back() == ')')
			{
				int depth = 0;
				bool wrapsAll = true;
				for (size_t i = 0; i + 1 < t.size(); ++i)
				{
					if (t[i] == '(') ++depth;
					else if (t[i] == ')') --depth;
					if (depth == 0) { wrapsAll = false; break; }
				}
				if (!wrapsAll) break;
				t = TrimWs(t.substr(1, t.size() - 2));
			}
			if (IsZeroScalarLiteral(t))
				return true;
			size_t idEnd = 0;
			while (idEnd < t.size() && IsIdentChar(t[idEnd])) ++idEnd;
			const std::string ctor = t.substr(0, idEnd);
			if (ctor != "vec2" && ctor != "ivec2" && ctor != "uvec2")
				return false;
			size_t lp = idEnd;
			while (lp < t.size() && std::isspace(static_cast<unsigned char>(t[lp]))) ++lp;
			if (lp >= t.size() || t[lp] != '(' || t.back() != ')')
				return false;
			const std::string inner = TrimWs(t.substr(lp + 1, t.size() - lp - 2));
			const size_t comma = inner.find(',');
			if (comma == std::string::npos)
				return IsZeroScalarLiteral(inner);
			if (inner.find(',', comma + 1) != std::string::npos)
				return false;
			return IsZeroScalarLiteral(inner.substr(0, comma)) && IsZeroScalarLiteral(inner.substr(comma + 1));
		}

		inline bool ExtractBalancedParenArg(const std::string& s, size_t openParen, std::string& outArg, size_t& outCloseParen)
		{
			if (openParen >= s.size() || s[openParen] != '(')
				return false;
			int depth = 1;
			size_t i = openParen + 1;
			while (i < s.size() && depth > 0)
			{
				if (s[i] == '(') ++depth;
				else if (s[i] == ')') --depth;
				if (depth > 0) ++i;
			}
			if (depth != 0 || i >= s.size())
				return false;
			outArg = s.substr(openParen + 1, i - (openParen + 1));
			outCloseParen = i;
			return true;
		}

		inline bool BindingUsesLinearTex(const std::string& strippedBody, const std::string& bindName, bool sameSizeHooked)
		{
			if (bindName.empty()) return false;
			const std::string texIdent = bindName + "_tex";
			const std::string texOffIdent = bindName + "_texOff";
			size_t pos = 0;
			while ((pos = strippedBody.find(texIdent, pos)) != std::string::npos)
			{
				const bool leftOk = (pos == 0) || (!IsIdentChar(strippedBody[pos - 1]) && strippedBody[pos - 1] != '.');
				const size_t endTex = pos + texIdent.size();
				if (leftOk && (endTex == strippedBody.size() || !IsIdentChar(strippedBody[endTex])))
				{
					size_t p = endTex;
					while (p < strippedBody.size() && std::isspace(static_cast<unsigned char>(strippedBody[p]))) ++p;
					if (p < strippedBody.size() && strippedBody[p] == '(')
						return true;
				}
				if (leftOk && strippedBody.compare(pos, texOffIdent.size(), texOffIdent) == 0)
				{
					const size_t endOff = pos + texOffIdent.size();
					if (endOff == strippedBody.size() || !IsIdentChar(strippedBody[endOff]))
					{
						size_t p = endOff;
						while (p < strippedBody.size() && std::isspace(static_cast<unsigned char>(strippedBody[p]))) ++p;
						if (p < strippedBody.size() && strippedBody[p] == '(')
						{
							std::string arg;
							size_t closeP = p;
							if (!ExtractBalancedParenArg(strippedBody, p, arg, closeP))
								return true;
							if (!(sameSizeHooked && IsZeroVec2OffsetArg(arg)))
								return true;
						}
					}
				}
				pos = endTex;
			}
			return false;
		}

		inline bool PassUsesLinearSampling(const std::string& strippedBody, bool sameSizePass)
		{
			size_t i = 0;
			while (i < strippedBody.size())
			{
				const unsigned char u = static_cast<unsigned char>(strippedBody[i]);
				if ((std::isalpha(u) != 0 || strippedBody[i] == '_') && (i == 0 || strippedBody[i - 1] != '.'))
				{
					const size_t start = i;
					while (i < strippedBody.size() && IsIdentChar(strippedBody[i])) ++i;
					const std::string ident = strippedBody.substr(start, i - start);
					size_t p = i;
					while (p < strippedBody.size() && std::isspace(static_cast<unsigned char>(strippedBody[p]))) ++p;
					if (p < strippedBody.size() && strippedBody[p] == '(')
					{
						if (ident.size() > 4 && ident.compare(ident.size() - 4, 4, "_tex") == 0)
							return true;
						if (ident.size() > 7 && ident.compare(ident.size() - 7, 7, "_texOff") == 0)
						{
							std::string arg;
							size_t closeP = p;
							if (!ExtractBalancedParenArg(strippedBody, p, arg, closeP))
								return true;
							if (!(sameSizePass && ident == "HOOKED_texOff" && IsZeroVec2OffsetArg(arg)))
								return true;
						}
					}
					continue;
				}
				++i;
			}
			return false;
		}
	}

	template <typename Lookup>
	bool EvalSizeExpr(const std::string& expr, Lookup lookup, int& result, std::string* error)
	{
		std::istringstream in(expr);
		std::string tok;
		std::vector<float> st;
		auto fail = [&](const std::string& why) { if (error) *error = "size expression '" + expr + "': " + why; return false; };
		while (in >> tok)
		{
			if (tok.size() == 1 && std::string("+-*/%><=").find(tok[0]) != std::string::npos)
			{
				if (st.size() < 2) return fail("stack underflow");
				const float b = st.back(); st.pop_back();
				const float a = st.back(); st.pop_back();
				float r = 0.0f;
				switch (tok[0])
				{
				case '+': r = a + b; break;
				case '-': r = a - b; break;
				case '*': r = a * b; break;
				case '/': r = a / b; break;
				case '%': r = std::fmod(a, b); break;
				case '>': r = a > b ? 1.0f : 0.0f; break;
				case '<': r = a < b ? 1.0f : 0.0f; break;
				default: r = std::fabs(a - b) <= 1e-6f * std::fmax(std::fabs(a), std::fabs(b)) ? 1.0f : 0.0f; break;
				}
				if (!std::isfinite(r)) return fail("illegal operation");
				st.push_back(r);
				continue;
			}
			if (tok == "!")
			{
				if (st.empty()) return fail("stack underflow");
				st.back() = st.back() == 0.0f ? 1.0f : 0.0f;
				continue;
			}
			float num = 0.0f;
			if (Detail::ParseFloatClassic(tok, num))
			{
				st.push_back(num);
				continue;
			}
			const size_t dot = tok.rfind('.');
			if (dot == std::string::npos || dot == 0)
				return fail("unknown token '" + tok + "'");
			const std::string name = tok.substr(0, dot), comp = tok.substr(dot + 1);
			char wh = 0;
			if (comp == "w" || comp == "width") wh = 'w';
			else if (comp == "h" || comp == "height") wh = 'h';
			else return fail("unknown component '" + comp + "'");
			int v = 0;
			if (!lookup(name, wh, v)) return fail("unknown texture '" + name + "'");
			st.push_back(static_cast<float>(v));
		}
		if (st.size() != 1) return fail("malformed stack");
		const float rounded = std::round(st[0]);   // roundf: half away from zero
		if (!std::isfinite(rounded) || rounded < 1.0f || rounded > 32768.0f)
			return fail("result out of range");
		result = static_cast<int>(rounded);
		return true;
	}
}
