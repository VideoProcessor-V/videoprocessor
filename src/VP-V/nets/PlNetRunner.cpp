// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "PlNetRunner.h"

#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/shaders.h>
#include <libplacebo/shaders/custom.h>

#include "RgbLumaDelta.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <utility>

// The libplacebo NetRunner (see PlNetRunner.h for the why and the shim). Compiled where libplacebo
// is linked: the renderer project (when wired) and VideoProcessor-Test.
namespace VpNets
{
	namespace
	{
		// Bounded per-pass mul-keyed shader header cache: 8 entries covers standard and
		// per-frame input scaling factors (e.g. SDR/HDR/POST_KERNEL mul variants) without
		// unbounded growth if a caller varies mul dynamically (#822).
		constexpr size_t kMaxHeaderCacheEntries = 8;

		constexpr const char* kMonoLumaDeltaPass =
			"//!PARAM vp_delta_scale\n"
			"//!TYPE float\n"
			"//!MINIMUM 0.0\n"
			"//!MAXIMUM 4.0\n"
			"1.0\n"
			"\n"
			"//!PARAM vp_clamp_unit\n"
			"//!TYPE float\n"
			"//!MINIMUM 0.0\n"
			"//!MAXIMUM 1.0\n"
			"0.0\n"
			"\n"
			"//!DESC VP luma delta (1-component POST_KERNEL range splice)\n"
			"//!HOOK LUMA\n"
			"//!BIND HOOKED\n"
			"//!BIND LUMA_BEFORE\n"
			"//!BIND LUMA_AFTER\n"
			"//!COMPONENTS 1\n"
			"\n"
			"vec4 hook() {\n"
			"    ivec2 p = ivec2(HOOKED_pos * HOOKED_size);\n"
			"    float y0 = texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul;\n"
			"    float d = (texelFetch(LUMA_AFTER_raw, p, 0).x * LUMA_AFTER_mul - texelFetch(LUMA_BEFORE_raw, p, 0).x * LUMA_BEFORE_mul) * vp_delta_scale;\n"
			"    if ((floatBitsToUint(d) & 0x7f800000u) == 0x7f800000u) d = 0.0;\n"
			"    if (vp_clamp_unit > 0.5) {\n"
			"        y0 = ((floatBitsToUint(y0) & 0x7f800000u) == 0x7f800000u) ? 0.0 : y0;\n"
			"        return vec4(clamp(y0 + d, 0.0, 1.0), 0.0, 0.0, 1.0);\n"
			"    }\n"
			"    return vec4(y0 + d, 0.0, 0.0, 1.0);\n"
			"}\n";

		const char* FamilyName(TexFormat intermediate, int comps)
		{
			const bool half = intermediate == TexFormat::Rgba16f;
			if (comps <= 1) return half ? "r16f" : "r32f";
			if (comps == 2) return half ? "rg16f" : "rg32f";
			return half ? "rgba16f" : "rgba32f";
		}

		struct ParsedSizeOp
		{
			enum class Kind { Literal, Lookup, Binary, UnaryNot };
			Kind kind = Kind::Literal;
			float literal = 0.0f;
			char op = 0;
			char wh = 0;
			std::string name;
			std::string stageKey;
			bool isHooked = false;
		};

		struct ParsedSizeExpr
		{
			bool valid = false;
			std::vector<ParsedSizeOp> ops;
		};

		ParsedSizeExpr PreparseSizeExpr(const std::string& expr, const std::string& hook)
		{
			ParsedSizeExpr out;
			if (expr.empty()) return out;
			std::istringstream in(expr);
			std::string tok;
			int depth = 0;
			while (in >> tok)
			{
				if (tok.size() == 1 && std::strchr("+-*/%><=", tok[0]) != nullptr)
				{
					if (depth < 2) return ParsedSizeExpr();
					--depth;
					ParsedSizeOp op;
					op.kind = ParsedSizeOp::Kind::Binary;
					op.op = tok[0];
					out.ops.push_back(std::move(op));
					continue;
				}
				if (tok == "!")
				{
					if (depth < 1) return ParsedSizeExpr();
					ParsedSizeOp op;
					op.kind = ParsedSizeOp::Kind::UnaryNot;
					out.ops.push_back(std::move(op));
					continue;
				}
				float num = 0.0f;
				if (Detail::ParseFloatClassic(tok, num))
				{
					++depth;
					ParsedSizeOp op;
					op.kind = ParsedSizeOp::Kind::Literal;
					op.literal = num;
					out.ops.push_back(std::move(op));
					continue;
				}
				const size_t dot = tok.rfind('.');
				if (dot == std::string::npos || dot == 0)
					return ParsedSizeExpr();
				const std::string name = tok.substr(0, dot), comp = tok.substr(dot + 1);
				char wh = 0;
				if (comp == "w" || comp == "width") wh = 'w';
				else if (comp == "h" || comp == "height") wh = 'h';
				else return ParsedSizeExpr();
				++depth;
				ParsedSizeOp op;
				op.kind = ParsedSizeOp::Kind::Lookup;
				op.wh = wh;
				op.name = name;
				op.isHooked = (name == "HOOKED");
				op.stageKey = op.isHooked ? ("@stage:" + hook) : ("@stage:" + name);
				out.ops.push_back(std::move(op));
			}
			if (depth != 1) return ParsedSizeExpr();
			out.valid = true;
			return out;
		}

		bool SameMuls(const std::vector<float>& a, const std::vector<float>& b)
		{
			if (a.size() != b.size()) return false;
			return a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
		}

		std::string ClampTanhCalls(const std::string& src)
		{
			std::string out;
			out.reserve(src.size() + 64);
			size_t i = 0;
			while (i < src.size())
			{
				if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '/')
				{
					const size_t nl = src.find('\n', i + 2);
					if (nl == std::string::npos)
					{
						out.append(src, i, std::string::npos);
						break;
					}
					out.append(src, i, nl - i + 1);
					i = nl + 1;
					continue;
				}
				if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*')
				{
					const size_t close = src.find("*/", i + 2);
					if (close == std::string::npos)
					{
						out.append(src, i, std::string::npos);
						break;
					}
					out.append(src, i, close - i + 2);
					i = close + 2;
					continue;
				}
				if (i + 4 < src.size() && src.compare(i, 4, "tanh") == 0 &&
					(i == 0 || (!Detail::IsIdentChar(src[i - 1]) && src[i - 1] != '.')))
				{
					size_t lp = i + 4;
					while (lp < src.size() && std::isspace(static_cast<unsigned char>(src[lp])))
						++lp;
					if (lp < src.size() && src[lp] == '(')
					{
						int depth = 1;
						size_t rp = lp + 1;
						while (rp < src.size() && depth > 0)
						{
							if (src[rp] == '/' && rp + 1 < src.size() && src[rp + 1] == '/')
							{
								const size_t nl = src.find('\n', rp + 2);
								rp = (nl == std::string::npos) ? src.size() : (nl + 1);
								continue;
							}
							if (src[rp] == '/' && rp + 1 < src.size() && src[rp + 1] == '*')
							{
								const size_t close = src.find("*/", rp + 2);
								rp = (close == std::string::npos) ? src.size() : (close + 2);
								continue;
							}
							if (src[rp] == '(') ++depth;
							else if (src[rp] == ')') --depth;
							if (depth > 0) ++rp;
						}
						if (depth == 0 && rp < src.size())
						{
							const std::string inner = ClampTanhCalls(src.substr(lp + 1, rp - (lp + 1)));
							out += "tanh(clamp(" + inner + ", -15.0, 15.0))";
							i = rp + 1;
							continue;
						}
					}
				}
				out.push_back(src[i]);
				++i;
			}
			return out;
		}

		std::string BuildScaledOutputBody(int components, float scale)
		{
			const std::string s = VpvGpu::Num(scale);
			if (components <= 1)
				return "vec4 vp_c = hook(); color = vec4(vp_c.x * " + s + ", 0.0, 0.0, 1.0);";
			if (components == 2)
				return "vec4 vp_c = hook(); color = vec4(vp_c.xy * " + s + ", 0.0, 1.0);";
			if (components == 3)
				return "vec4 vp_c = hook(); color = vec4(vp_c.xyz * " + s + ", vp_c.w);";
			return "color = hook() * " + s + ";";
		}
	}

	struct PlNetRunner::Impl
	{
		struct StageBind
		{
			std::string hook;
			std::string stageKey;
			std::string srcName;
		};

		struct HeaderCacheEntry
		{
			std::vector<float> muls;
			std::string fullHeader;
		};

		struct PreparedPass
		{
			std::string stageKey;                      // "@stage:" + pass.hook
			std::string poolKey;                       // outputKey + ("#storage" | "#render")
			std::vector<std::string> bindRawNames;     // b + "_raw"
			std::vector<std::string> bindStageKeys;    // "@stage:" + (b == "HOOKED" ? pass.hook : b)
			std::vector<bool> bindIsHooked;
			std::vector<bool> bindUsesTex;             // identifier-bounded _tex/_texOff linear sampling
			std::vector<size_t> usedParamIndices;      // indices into pkg.params referenced by pass.body
			std::vector<std::string> headerParts;      // static macro template pieces split around each *_mul literal
			std::vector<HeaderCacheEntry> headerCache; // bounded mul-keyed fullHeader cache (#822)
			size_t nextEvict = 0;
			ParsedSizeExpr widthExpr;
			ParsedSizeExpr heightExpr;
			pl_fmt format = nullptr;

			const std::string& FullHeader(const std::vector<float>& muls)
			{
				for (const HeaderCacheEntry& e : headerCache)
					if (SameMuls(e.muls, muls))
						return e.fullHeader;
				std::string assembled;
				size_t reserveLen = muls.size() * 16;
				for (const std::string& part : headerParts) reserveLen += part.size();
				assembled.reserve(reserveLen);
				assembled += headerParts[0];
				for (size_t j = 0; j < muls.size(); ++j)
				{
					assembled += VpvGpu::Num(muls[j]);
					assembled += headerParts[j + 1];
				}
				if (headerCache.size() < kMaxHeaderCacheEntries)
				{
					HeaderCacheEntry entry;
					entry.muls = muls;
					entry.fullHeader = std::move(assembled);
					headerCache.push_back(std::move(entry));
					return headerCache.back().fullHeader;
				}
				HeaderCacheEntry& slot = headerCache[nextEvict];
				nextEvict = (nextEvict + 1) % kMaxHeaderCacheEntries;
				slot.muls = muls;
				slot.fullHeader = std::move(assembled);
				return slot.fullHeader;
			}
		};

		struct PreparedFusedLayer
		{
			std::string stageKey;                      // "@stage:" + L.hook
			std::vector<std::string> inputStageKeys;
			std::vector<bool> inputIsHooked;
			std::vector<std::string> inputDescNames;   // "NFI0_raw", ...
			std::vector<std::string> outputDescNames;  // "NFO0", ...
			std::vector<std::string> outputPoolKeys;   // L.outputs[o] + "#storage"
			std::string gateStageKey;
			bool gateIsHooked = false;
			ParsedSizeExpr widthExpr;
			ParsedSizeExpr heightExpr;
			pl_fmt format = nullptr;
		};

		pl_gpu gpu = nullptr;
		NetPackage pkg;
		NetPrepareParams params;
		std::map<std::string, pl_tex> pool;      // SAVE name / "@stage:<hook>" -> texture (kept across frames)
		pl_tex zeroMask = nullptr;
		std::vector<pl_timer> timers;            // one per pass
		std::map<std::string, pl_tex> current;   // this run's name -> texture (inputs, saves, stage writes)
		std::map<std::string, float> currentMul;
		std::string outputKey;
		bool prepared = false;
		// Fusion plan: layer per first pass index.
		std::vector<ConvLayer> layers;
		std::vector<FusedShader> fused;
		std::map<size_t, size_t> layerAt;
		bool fp16Storage = false;
		// Prepare-time precomputed metadata & reusable per-run scratch (REP-09).
		std::string hookedName;
		std::string scaledOutputBody;
		std::vector<StageBind> stageBinds;
		std::vector<PreparedPass> preparedPasses;
		std::vector<PreparedFusedLayer> preparedFused;
		std::vector<pl_tex> scratchFusedIns;
		std::vector<pl_tex> scratchFusedOuts;
		std::vector<pl_tex> scratchBusyTex;
		std::vector<pl_shader_desc> scratchDescs;
		std::vector<pl_shader_var> scratchVars;
		std::vector<float> scratchFvals;
		std::vector<int> scratchIvals;
		std::vector<float> scratchMuls;
		std::vector<float> scratchEvalStack;
		std::string scratchAliasHeader;
		std::string scratchFullHeader;
		VpvGpu::ParamSsboPool paramSsboPool;
		bool renderKeyArmed = false;
		uint64_t armedRenderKey = 0;
		std::unique_ptr<PlNetRunner> monoDeltaRunner;

		void Destroy(bool forgetOnly = false)
		{
			if (monoDeltaRunner)
			{
				if (forgetOnly) monoDeltaRunner->ForgetGpuHandles();
				else monoDeltaRunner->Release();
				monoDeltaRunner.reset();
			}
			if (gpu && !forgetOnly)
			{
				for (auto& kv : pool) pl_tex_destroy(gpu, &kv.second);
				pool.clear();
				pl_tex_destroy(gpu, &zeroMask);
				for (pl_timer& t : timers) pl_timer_destroy(gpu, &t);
				timers.clear();
				paramSsboPool.Destroy(gpu);
			}
			else
			{
				pool.clear();
				zeroMask = nullptr;
				timers.clear();
				paramSsboPool.Forget();
			}
			renderKeyArmed = false;
			armedRenderKey = 0;
			gpu = nullptr;
			current.clear();
			currentMul.clear();
			outputKey.clear();
			layers.clear();
			fused.clear();
			layerAt.clear();
			hookedName.clear();
			scaledOutputBody.clear();
			stageBinds.clear();
			preparedPasses.clear();
			preparedFused.clear();
		}

		// mpv binding order: HOOKED = the hooked stage; a stage name = its current texture (a pass
		// without SAVE may have replaced it); else a saved texture or an input.
		template <typename Map>
		static typename Map::const_iterator Find(const Map& m, const std::string& name, const std::string& hook)
		{
			if (name == "HOOKED") return m.find("@stage:" + hook);
			const auto st = m.find("@stage:" + name);
			return st != m.end() ? st : m.find(name);
		}
		template <typename Map>
		static typename Map::const_iterator FindPrecomputed(const Map& m, const std::string& name, const std::string& stageKey, bool isHooked)
		{
			const auto st = m.find(stageKey);
			if (isHooked) return st;
			return st != m.end() ? st : m.find(name);
		}
		pl_tex Lookup(const std::string& name, const std::string& hook) const
		{
			const auto it = Find(current, name, hook);
			return it == current.end() ? nullptr : it->second;
		}
		pl_tex LookupPrecomputed(const std::string& name, const std::string& stageKey, bool isHooked) const
		{
			const auto it = FindPrecomputed(current, name, stageKey, isHooked);
			return it == current.end() ? nullptr : it->second;
		}
		float MulOfPrecomputed(const std::string& name, const std::string& stageKey, bool isHooked) const
		{
			const auto it = FindPrecomputed(currentMul, name, stageKey, isHooked);
			return it == currentMul.end() ? 1.0f : it->second;
		}

		bool EvalSize(const ParsedSizeExpr& parsed, const std::string& rawExpr, const std::string& hook, int& result, std::string* error)
		{
			if (!parsed.valid)
			{
				auto lookup = [&](const std::string& n, char wh, int& v)
				{
					const pl_tex t = Lookup(n, hook);
					if (!t) return false;
					v = wh == 'w' ? t->params.w : t->params.h;
					return true;
				};
				return EvalSizeExpr(rawExpr, lookup, result, error);
			}
			scratchEvalStack.clear();
			for (const ParsedSizeOp& op : parsed.ops)
			{
				if (op.kind == ParsedSizeOp::Kind::Literal)
				{
					scratchEvalStack.push_back(op.literal);
				}
				else if (op.kind == ParsedSizeOp::Kind::Lookup)
				{
					const pl_tex t = LookupPrecomputed(op.name, op.stageKey, op.isHooked);
					if (!t)
					{
						if (error) *error = "size expression '" + rawExpr + "': unknown texture '" + op.name + "'";
						return false;
					}
					scratchEvalStack.push_back(static_cast<float>(op.wh == 'w' ? t->params.w : t->params.h));
				}
				else if (op.kind == ParsedSizeOp::Kind::UnaryNot)
				{
					scratchEvalStack.back() = scratchEvalStack.back() == 0.0f ? 1.0f : 0.0f;
				}
				else
				{
					const float b = scratchEvalStack.back(); scratchEvalStack.pop_back();
					const float a = scratchEvalStack.back(); scratchEvalStack.pop_back();
					float r = 0.0f;
					switch (op.op)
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
					if (!std::isfinite(r))
					{
						if (error) *error = "size expression '" + rawExpr + "': illegal operation";
						return false;
					}
					scratchEvalStack.push_back(r);
				}
			}
			const float rounded = std::round(scratchEvalStack[0]);
			if (!std::isfinite(rounded) || rounded < 1.0f || rounded > 32768.0f)
			{
				if (error) *error = "size expression '" + rawExpr + "': result out of range";
				return false;
			}
			result = static_cast<int>(rounded);
			return true;
		}

		// A pooled pass texture of the right size and format.
		pl_tex TextureByPoolKey(const std::string& poolKey, int w, int h, pl_fmt fmt, bool compute)
		{
			// The usage is part of the key: a fragment pass needs a renderable texture, a compute pass
			// a storable one, and a fused layer falling back to its exported passes must not get the
			// other kind (audit 2026-10-24).
			pl_tex& t = pool[poolKey];
			if (t && t->params.w == w && t->params.h == h && t->params.format == fmt)
				return t;
			pl_tex_destroy(gpu, &t);
			pl_tex_params p{};
			p.w = w;
			p.h = h;
			p.format = fmt;
			p.sampleable = true;
			p.renderable = !compute && (fmt->caps & PL_FMT_CAP_RENDERABLE);
			p.storable = compute && (fmt->caps & PL_FMT_CAP_STORABLE);
			p.blit_src = (fmt->caps & PL_FMT_CAP_BLITTABLE) != 0;
			t = pl_tex_create(gpu, &p);
			return t;
		}

		// Acquires an output texture that never collides with any bound input/gate/sibling-output
		// pl_tex of this pass or fused layer (prevents self-SAVE resize UAF and D3D11 SRV+RTV/UAV hazard).
		pl_tex AcquireOutputTexture(const std::string& basePoolKey, int w, int h, pl_fmt fmt, bool compute,
			const pl_tex* disallow, size_t numDisallow)
		{
			std::string altKey;
			for (size_t attempt = 0; ; ++attempt)
			{
				const std::string& key = (attempt == 0)
					? basePoolKey
					: (altKey = basePoolKey + (attempt == 1 ? std::string("#ping") : ("#ping" + std::to_string(attempt))));
				const auto it = pool.find(key);
				const pl_tex existing = (it != pool.end()) ? it->second : nullptr;
				bool busy = false;
				if (existing != nullptr)
				{
					for (size_t k = 0; k < numDisallow; ++k)
					{
						if (disallow[k] == existing)
						{
							busy = true;
							break;
						}
					}
				}
				if (!busy)
					return TextureByPoolKey(key, w, h, fmt, compute);
			}
		}

		pl_fmt PassFormat(const NetPass& pass, bool isLast, bool r16Disabled) const
		{
			const unsigned need = static_cast<unsigned>(PL_FMT_CAP_SAMPLEABLE) | static_cast<unsigned>(pass.IsCompute() ? PL_FMT_CAP_STORABLE : PL_FMT_CAP_RENDERABLE);
			auto ok = [&](pl_fmt f) { return f && (static_cast<unsigned>(f->caps) & need) == need; };
			if (isLast)
			{
				// The net output keeps full precision: fp16 has ~0.5 code steps near white.
				if (params.output == TexFormat::R16Unorm)
				{
					const pl_fmt f = r16Disabled ? nullptr : pl_find_named_fmt(gpu, "r16");
					return ok(f) ? f : nullptr;
				}
				pl_fmt f = pl_find_named_fmt(gpu, FamilyName(TexFormat::Rgba32f, pass.components));
				if (ok(f)) return f;
				f = pl_find_named_fmt(gpu, "rgba32f");
				return ok(f) ? f : nullptr;
			}
			pl_fmt f = pl_find_named_fmt(gpu, FamilyName(params.intermediate, pass.components));
			if (ok(f)) return f;
			f = pl_find_named_fmt(gpu, FamilyName(params.intermediate, 4));
			return ok(f) ? f : nullptr;
		}
	};

	// One fused layer: 1 = ran, 0 = not fusable this frame (sizes), -1 = error.
	int PlNetRunner::RunFusedLayer(const ConvLayer& L, const FusedShader& fs, void* dispatchPtr, void* timerPtr, std::string* error)
	{
		Impl& m = *impl;
		const Impl::PreparedFusedLayer* pf = nullptr;
		for (size_t idx = 0; idx < m.layers.size(); ++idx)
		{
			if (&m.layers[idx] == &L)
			{
				pf = &m.preparedFused[idx];
				break;
			}
		}
		if (!pf) return 0;
		const pl_dispatch dispatch = static_cast<pl_dispatch>(dispatchPtr);
		const auto hookedIt = m.current.find(pf->stageKey);
		const pl_tex hooked = hookedIt == m.current.end() ? nullptr : hookedIt->second;
		if (!hooked) return 0;
		int w = hooked->params.w, h = hooked->params.h;
		if (!L.width.empty())
		{
			if (!m.EvalSize(pf->widthExpr, L.width, L.hook, w, nullptr) ||
				!m.EvalSize(pf->heightExpr, L.height, L.hook, h, nullptr))
				return 0;
		}
		if (w < 2 || h < 2 || static_cast<uint32_t>(w) > m.gpu->limits.max_tex_2d_dim || static_cast<uint32_t>(h) > m.gpu->limits.max_tex_2d_dim)
			return 0;
		m.scratchFusedIns.clear();
		m.scratchBusyTex.clear();
		for (size_t g = 0; g < L.inputs.size(); ++g)
		{
			const pl_tex t = m.LookupPrecomputed(L.inputs[g], pf->inputStageKeys[g], pf->inputIsHooked[g]);
			if (!t || t->params.w != w || t->params.h != h ||
				m.MulOfPrecomputed(L.inputs[g], pf->inputStageKeys[g], pf->inputIsHooked[g]) != 1.0f)
				return 0;
			m.scratchFusedIns.push_back(t);
			m.scratchBusyTex.push_back(t);
		}
		pl_tex gate = nullptr;
		if (!L.gate.empty())
		{
			gate = m.LookupPrecomputed(L.gate, pf->gateStageKey, pf->gateIsHooked);
			if (!gate || m.MulOfPrecomputed(L.gate, pf->gateStageKey, pf->gateIsHooked) != 1.0f)
				return 0;
			m.scratchBusyTex.push_back(gate);
		}
		if (!pf->format)
		{
			if (error) *error = m.pkg.name + ": fused layer: texture creation failed";
			return -1;
		}
		m.scratchFusedOuts.clear();
		for (size_t o = 0; o < L.outputs.size(); ++o)
		{
			const pl_tex t = m.AcquireOutputTexture(pf->outputPoolKeys[o], w, h, pf->format, true,
				m.scratchBusyTex.data(), m.scratchBusyTex.size());
			if (!t)
			{
				if (error) *error = m.pkg.name + ": fused layer: texture creation failed";
				return -1;
			}
			m.scratchFusedOuts.push_back(t);
			m.scratchBusyTex.push_back(t);
		}
		m.scratchDescs.clear();
		m.scratchAliasHeader.clear();
		auto pushUniqueFusedSampled = [&](const char* descName, pl_tex tex)
		{
			for (const pl_shader_desc& existing : m.scratchDescs)
			{
				if (existing.desc.type == PL_DESC_SAMPLED_TEX && existing.binding.object == tex)
				{
					m.scratchAliasHeader += std::string("#define ") + descName + " " + existing.desc.name + "\n";
					return;
				}
			}
			m.scratchDescs.push_back(VpvGpu::Sampled(descName, tex));
		};
		for (size_t g = 0; g < m.scratchFusedIns.size(); ++g)
			pushUniqueFusedSampled(pf->inputDescNames[g].c_str(), m.scratchFusedIns[g]);
		if (gate)
			pushUniqueFusedSampled("NFG_raw", gate);
		for (size_t o = 0; o < m.scratchFusedOuts.size(); ++o)
			m.scratchDescs.push_back(VpvGpu::Storage(pf->outputDescNames[o].c_str(), m.scratchFusedOuts[o]));
		const char* fusedHeaderPtr = fs.glsl.c_str();
		if (!m.scratchAliasHeader.empty())
		{
			m.scratchFullHeader.clear();
			m.scratchFullHeader.reserve(m.scratchAliasHeader.size() + fs.glsl.size());
			m.scratchFullHeader += m.scratchAliasHeader;
			m.scratchFullHeader += fs.glsl;
			fusedHeaderPtr = m.scratchFullHeader.c_str();
		}
		const int size[2] = { w, h };
		pl_shader_var sv{};
		sv.var = pl_var_ivec2("nf_size");
		sv.data = size;
		const VpvGpu::PassStatus st = VpvGpu::PassDetailedWithParamSsboOverflow(m.gpu, dispatch, m.paramSsboPool,
			"VP fused conv layer", fusedHeaderPtr, "hook();",
			m.scratchDescs.data(), static_cast<int>(m.scratchDescs.size()), &sv, 1,
			(w + fs.tileX - 1) / fs.tileX, (h + fs.tileY - 1) / fs.tileY,
			fs.sharedBytes, fs.groupX, fs.groupY, static_cast<pl_timer>(timerPtr));
		if (st != VpvGpu::PassStatus::Ok)
		{
			if (error)
				*error = m.pkg.name + (st == VpvGpu::PassStatus::DispatchFailed
					? ": fused layer dispatch failed" : ": fused layer refused by pl_shader_custom");
			return -1;
		}
		for (size_t o = 0; o < m.scratchFusedOuts.size(); ++o)
		{
			m.current[L.outputs[o]] = m.scratchFusedOuts[o];
			m.currentMul[L.outputs[o]] = 1.0f;
		}
		return 1;
	}

	PlNetRunner::PlNetRunner() : impl(new Impl()) {}
	PlNetRunner::~PlNetRunner() { Release(); }

	NetCapabilities PlNetRunner::Capabilities(const NetDeviceContext& device) const
	{
		NetCapabilities c;
		c.fragment = false;
		const pl_gpu gpu = static_cast<pl_gpu>(device.gpu);
		if (!gpu || !device.dispatch) return c;
		c.fragment = true;
		c.compute = gpu->glsl.compute;
		c.maxTextureSize = static_cast<int>(gpu->limits.max_tex_2d_dim);
		auto probe = [&](const char* name, TexFormat f, bool& renderable, bool& storable, bool& linear)
		{
			const bool off = std::find(disabled.begin(), disabled.end(), f) != disabled.end();
			const pl_fmt fmt = off ? nullptr : pl_find_named_fmt(gpu, name);
			renderable = fmt && (fmt->caps & PL_FMT_CAP_RENDERABLE) && (fmt->caps & PL_FMT_CAP_SAMPLEABLE);
			storable = fmt && (fmt->caps & PL_FMT_CAP_STORABLE);
			linear = fmt && (fmt->caps & PL_FMT_CAP_LINEAR);
		};
		// A family counts only if every width the passes use (r, rg, rgba) has the capability; a
		// compute pass falls back to rgba when r/rg is not storable, so storable is judged on rgba.
		auto family = [&](const char* r, const char* rg, const char* rgba, TexFormat f, bool& ren, bool& sto, bool& lin)
		{
			bool r1, s1, l1, r2, s2, l2, r4, s4, l4;
			probe(r, f, r1, s1, l1);
			probe(rg, f, r2, s2, l2);
			probe(rgba, f, r4, s4, l4);
			ren = r1 && r2 && r4;
			sto = s4;
			lin = l1 && l2 && l4;
		};
		family("r16f", "rg16f", "rgba16f", TexFormat::Rgba16f, c.renderableRgba16f, c.storableRgba16f, c.linearRgba16f);
		family("r32f", "rg32f", "rgba32f", TexFormat::Rgba32f, c.renderableRgba32f, c.storableRgba32f, c.linearRgba32f);
		return c;
	}

	bool PlNetRunner::Prepare(const NetDeviceContext& device, const NetPackage& pkg, const NetPrepareParams& params, std::string* error)
	{
		const pl_gpu nextGpu = static_cast<pl_gpu>(device.gpu);
		if (impl->gpu && impl->gpu != nextGpu)
			ForgetGpuHandles();
		else
			Release();
		Impl& m = *impl;
		m.gpu = nextGpu;
		if (!m.gpu || !device.dispatch)
		{
			if (error) *error = "no libplacebo gpu/dispatch";
			return false;
		}
		const CapabilityResult caps = CheckCapabilities(pkg, Capabilities(device));
		if (!caps.ok)
		{
			if (error) *error = caps.reason;
			return false;
		}
		if (params.intermediate != TexFormat::Rgba16f && params.intermediate != TexFormat::Rgba32f)
		{
			if (error) *error = "intermediates must be rgba16f or rgba32f";
			return false;
		}
		// Fused fp16 storage lowers the intermediate format: only where the fingerprint allows it.
		if (fusion && fusedFp16 && EffectiveIntermediate(pkg, params.intermediate) != TexFormat::Rgba16f)
		{
			if (error) *error = "fused fp16 storage refused: the fingerprint does not allow fp16 intermediates";
			return false;
		}
		m.pkg = pkg;
		m.params = params;
		// HLSL tanh can return NaN for |x| above ~44; tanh(15) is already 1 in float, so clamping the
		// argument across arbitrarily nested expressions changes nothing else (audit 2026-10-24, NET-06).
		for (NetPass& p : m.pkg.passes)
			p.body = ClampTanhCalls(p.body);
		m.layers.clear();
		m.fused.clear();
		m.layerAt.clear();
		m.preparedFused.clear();
		m.fp16Storage = fusedFp16;
		if (fusion && m.gpu->glsl.compute)
		{
			const pl_fmt store = pl_find_named_fmt(m.gpu, fusedFp16 ? "rgba16f" : (params.intermediate == TexFormat::Rgba16f ? "rgba16f" : "rgba32f"));
			const bool storable = store && (store->caps & PL_FMT_CAP_STORABLE) && (store->caps & PL_FMT_CAP_SAMPLEABLE);
			size_t overflowFusedCount = 0;
			for (const ConvLayer& L : ExtractConvLayers(pkg))
			{
				FusedShader fs = FusedLayerGlsl(L, fusedKind, fusedFp16);
				const std::string layerStageKey = "@stage:" + L.hook;
				std::vector<std::string> uniqueFusedSampled;
				uniqueFusedSampled.reserve(L.inputs.size() + 1u);
				auto addUniqueFusedSampled = [&](const std::string& nm)
				{
					const std::string key = (nm == "HOOKED") ? layerStageKey : ("@stage:" + nm);
					if (std::find(uniqueFusedSampled.begin(), uniqueFusedSampled.end(), key) == uniqueFusedSampled.end())
						uniqueFusedSampled.push_back(key);
				};
				for (const std::string& inName : L.inputs)
					addUniqueFusedSampled(inName);
				if (!L.gate.empty())
					addUniqueFusedSampled(L.gate);
				const size_t fusedDescs = uniqueFusedSampled.size() + L.outputs.size();
				const bool needsSsboOverflow = fusedDescs >= static_cast<size_t>(VpvGpu::kD3D11CommonShaderCbvSlotCount);
				const bool ssboOverflowOk = !needsSsboOverflow
					|| (m.gpu->limits.max_ssbo_size > 0 && overflowFusedCount < VpvGpu::kMaxParamSsboOverflowPassesPerFrame);
				// Stays exported when the tile does not fit shared memory, unique sampled inputs exceed
				// D3D11's 16 sampler slots (s0..s15), outputs exceed D3D11's 8 FL11_0 compute UAV slots,
				// or D3D11 14-CBV overflow cannot spill cleanly into the SSBO pool.
				if (!storable || fs.sharedBytes > m.gpu->glsl.max_shmem_size ||
				    uniqueFusedSampled.size() > static_cast<size_t>(VpvGpu::kD3D11CommonShaderSamplerSlotCount) ||
				    L.outputs.size() > static_cast<size_t>(VpvGpu::kD3D11FeatureLevel11_0UavSlotCount) ||
				    !ssboOverflowOk)
					continue;
				if (needsSsboOverflow) ++overflowFusedCount;
				m.layerAt[L.passes.front()] = m.layers.size();
				Impl::PreparedFusedLayer pf;
				pf.stageKey = "@stage:" + L.hook;
				pf.inputStageKeys.reserve(L.inputs.size());
				pf.inputIsHooked.reserve(L.inputs.size());
				pf.inputDescNames.reserve(L.inputs.size());
				for (size_t g = 0; g < L.inputs.size(); ++g)
				{
					const bool isHooked = (L.inputs[g] == "HOOKED");
					pf.inputIsHooked.push_back(isHooked);
					pf.inputStageKeys.push_back(isHooked ? pf.stageKey : ("@stage:" + L.inputs[g]));
					pf.inputDescNames.push_back("NFI" + std::to_string(g) + "_raw");
				}
				pf.outputDescNames.reserve(L.outputs.size());
				pf.outputPoolKeys.reserve(L.outputs.size());
				for (size_t o = 0; o < L.outputs.size(); ++o)
				{
					pf.outputDescNames.push_back("NFO" + std::to_string(o));
					pf.outputPoolKeys.push_back(L.outputs[o] + "#storage");
				}
				if (!L.gate.empty())
				{
					pf.gateIsHooked = (L.gate == "HOOKED");
					pf.gateStageKey = pf.gateIsHooked ? pf.stageKey : ("@stage:" + L.gate);
				}
				if (!L.width.empty())
				{
					pf.widthExpr = PreparseSizeExpr(L.width, L.hook);
					pf.heightExpr = PreparseSizeExpr(L.height, L.hook);
				}
				pf.format = store;
				m.layers.push_back(L);
				m.fused.push_back(std::move(fs));
				m.preparedFused.push_back(std::move(pf));
			}
		}
		// Precompute per-pass binding descriptors, param masks, RPN size ASTs, and static macro
		// template pieces ONCE in Prepare() (after the tanh body rewrite above) so steady-state
		// Run() does zero body scans, zero header template rebuilds, and minimal heap allocs.
		const bool postKernel = m.pkg.contract.site == RunSite::PostKernelHook;
		const bool r16Disabled = std::find(disabled.begin(), disabled.end(), TexFormat::R16Unorm) != disabled.end();
		m.hookedName = postKernel ? "SCALER_OUT" : "HOOKED";
		m.scaledOutputBody = BuildScaledOutputBody(m.pkg.passes.back().components, m.params.outputScale);
		m.stageBinds.clear();
		m.preparedPasses.clear();
		m.preparedPasses.reserve(m.pkg.passes.size());
		size_t maxDescs = 2;
		size_t maxBinds = 0;
		for (size_t i = 0; i < m.pkg.passes.size(); ++i)
		{
			const NetPass& pass = m.pkg.passes[i];
			const bool isLast = i + 1 == m.pkg.passes.size();
			const std::string stageKey = "@stage:" + pass.hook;
			const std::string strippedBody = Detail::StripGlslComments(pass.body);
			const bool sameSizePass = pass.width.empty() && pass.height.empty();
			bool seenStage = false;
			for (const Impl::StageBind& sb : m.stageBinds)
				if (sb.stageKey == stageKey) { seenStage = true; break; }
			if (!seenStage)
			{
				Impl::StageBind sb;
				sb.hook = pass.hook;
				sb.stageKey = stageKey;
				sb.srcName = pass.hook == "SCALER_SRC" ? "SCALER_SRC" : m.hookedName;
				m.stageBinds.push_back(std::move(sb));
			}
			Impl::PreparedPass pp;
			pp.stageKey = stageKey;
			const std::string baseKey = pass.save.empty()
				? ("@out:" + pass.hook + (isLast ? std::string() : "#" + std::to_string(i)))
				: pass.save;
			pp.poolKey = baseKey + (pass.IsCompute() ? "#storage" : "#render");
			pp.bindRawNames.reserve(pass.binds.size());
			pp.bindStageKeys.reserve(pass.binds.size());
			pp.bindIsHooked.reserve(pass.binds.size());
			pp.bindUsesTex.reserve(pass.binds.size());
			pp.headerParts.reserve(pass.binds.size() + 1);
			std::string cur = pass.IsCompute()
				? "#define VPNN_POS ((vec2(gl_GlobalInvocationID.xy) + vec2(0.5)) / vpnn_out_size)\n"
				: "#define VPNN_POS (gl_FragCoord.xy / vpnn_out_size)\n";
			for (const std::string& b : pass.binds)
			{
				pp.bindRawNames.push_back(b + "_raw");
				const bool isHooked = (b == "HOOKED");
				pp.bindIsHooked.push_back(isHooked);
				pp.bindStageKeys.push_back(isHooked ? stageKey : ("@stage:" + b));
				pp.bindUsesTex.push_back(Detail::BindingUsesLinearTex(strippedBody, b, isHooked && sameSizePass));
				cur += "#define " + b + "_pos VPNN_POS\n";
				cur += "#define " + b + "_size vec2(textureSize(" + b + "_raw, 0))\n";
				cur += "#define " + b + "_pt (vec2(1.0) / " + b + "_size)\n";
				cur += "#define " + b + "_mul ";
				pp.headerParts.push_back(std::move(cur));
				cur = "\n";
				cur += "#define " + b + "_tex(pos) (" + b + "_mul * textureLod(" + b + "_raw, pos, 0.0))\n";
				cur += "#define " + b + "_texOff(off) " + b + "_tex(" + b + "_pos + " + b + "_pt * vec2(off))\n";
			}
			cur += pass.body;
			pp.headerParts.push_back(std::move(cur));
			for (size_t k = 0; k < m.pkg.params.size(); ++k)
			{
				if (Detail::ContainsGlslIdent(strippedBody, m.pkg.params[k].name))
					pp.usedParamIndices.push_back(k);
			}
			if (!pass.width.empty())
			{
				pp.widthExpr = PreparseSizeExpr(pass.width, pass.hook);
				pp.heightExpr = PreparseSizeExpr(pass.height, pass.hook);
			}
			if (m.gpu->limits.max_pushc_size == 0 && m.gpu->limits.max_variable_comps == 0)
			{
				std::vector<std::string> uniqueSampledKeys;
				uniqueSampledKeys.reserve(pp.bindStageKeys.size());
				for (const std::string& sk : pp.bindStageKeys)
				{
					if (std::find(uniqueSampledKeys.begin(), uniqueSampledKeys.end(), sk) == uniqueSampledKeys.end())
						uniqueSampledKeys.push_back(sk);
				}
				if (uniqueSampledKeys.size() > static_cast<size_t>(VpvGpu::kD3D11CommonShaderSamplerSlotCount))
				{
					if (error)
						*error = m.pkg.name + ": pass " + std::to_string(i) + " '" + pass.desc + "': " +
							std::to_string(uniqueSampledKeys.size()) + " unique sampled textures exceed D3D11 16-sampler limit";
					return false;
				}
			}
			pp.format = m.PassFormat(pass, isLast, r16Disabled);
			if (!pp.format)
			{
				if (error) *error = m.pkg.name + ": pass " + std::to_string(i) + " '" + pass.desc + "': no usable texture format for this pass";
				return false;
			}
			maxBinds = (std::max)(maxBinds, pass.binds.size());
			maxDescs = (std::max)(maxDescs, pass.binds.size() + 1);
			m.preparedPasses.push_back(std::move(pp));
		}
		size_t maxFusedIns = 0, maxFusedOuts = 0;
		for (const ConvLayer& L : m.layers)
		{
			maxFusedIns = (std::max)(maxFusedIns, L.inputs.size());
			maxFusedOuts = (std::max)(maxFusedOuts, L.outputs.size());
			maxDescs = (std::max)(maxDescs, L.inputs.size() + L.outputs.size() + 1);
		}
		m.scratchFusedIns.reserve(maxFusedIns);
		m.scratchFusedOuts.reserve(maxFusedOuts);
		m.scratchBusyTex.reserve(maxDescs + 1);
		m.scratchDescs.reserve(maxDescs);
		m.scratchVars.reserve(m.pkg.params.size() + 1);
		m.scratchFvals.resize(m.pkg.params.size());
		m.scratchIvals.resize(m.pkg.params.size());
		m.scratchMuls.reserve(maxBinds);
		m.scratchEvalStack.reserve(16);
		for (size_t i = 0; i < pkg.passes.size(); ++i)
			m.timers.push_back(pl_timer_create(m.gpu));   // may be null (no timer support): safe
		m.prepared = true;
		return true;
	}

	void PlNetRunner::ForgetGpuHandles()
	{
		// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
		if (lumaRunner) { lumaRunner->ForgetGpuHandles(); lumaRunner.reset(); }
		if (srcLumaRunner) { srcLumaRunner->ForgetGpuHandles(); srcLumaRunner.reset(); }
		if (deltaRunner) { deltaRunner->ForgetGpuHandles(); deltaRunner.reset(); }
		impl->Destroy(true);
		impl->prepared = false;
	}

	void* PlNetRunner::OwnerGpu() const
	{
		return impl ? static_cast<void*>(const_cast<pl_gpu_t*>(impl->gpu)) : nullptr;
	}

	void PlNetRunner::Release()
	{
		if (lumaRunner) { lumaRunner->Release(); lumaRunner.reset(); }
		if (srcLumaRunner) { srcLumaRunner->Release(); srcLumaRunner.reset(); }
		if (deltaRunner) { deltaRunner->Release(); deltaRunner.reset(); }
		impl->Destroy();
		impl->prepared = false;
	}

	void PlNetRunner::BeginRenderFrame(uint64_t renderKey) noexcept
	{
		if (!impl)
			return;
		impl->renderKeyArmed = true;
		impl->armedRenderKey = renderKey;
		impl->paramSsboPool.BeginRenderFrame(renderKey);
		if (lumaRunner) lumaRunner->BeginRenderFrame(renderKey);
		if (srcLumaRunner) srcLumaRunner->BeginRenderFrame(renderKey);
		if (deltaRunner) deltaRunner->BeginRenderFrame(renderKey);
		if (impl->monoDeltaRunner) impl->monoDeltaRunner->BeginRenderFrame(renderKey);
	}

	size_t PlNetRunner::FusedLayers() const { return impl->layers.size(); }

	TexFormat PlNetRunner::EffectiveIntermediate(const NetPackage& pkg, TexFormat chosen) const
	{
		if (!fusion || !fusedFp16) return chosen;
		const NetFingerprint& fp = pkg.fingerprint;
		const bool fp16Ok = fp.intermediate == TexFormat::Rgba16f || (fp.intermediate == TexFormat::Rgba32f && fp.fp16Allowed);
		return fp16Ok ? TexFormat::Rgba16f : TexFormat::Unknown;   // Unknown: never matches a fingerprint
	}

	void* PlNetRunner::Intermediate(const std::string& name) const
	{
		if (name.empty())
		{
			const auto it = impl->current.find(impl->outputKey);
			return it == impl->current.end() ? nullptr : const_cast<pl_tex_t*>(it->second);
		}
		const auto it = impl->current.find(name);
		return it == impl->current.end() ? nullptr : const_cast<pl_tex_t*>(it->second);
	}

	NetDeviceContext PlNetRunner::DeviceFromHook(const pl_hook_params* params)
	{
		NetDeviceContext d;
		if (params)
		{
			d.gpu = const_cast<pl_gpu_t*>(params->gpu);
			d.dispatch = params->dispatch;
		}
		return d;
	}

	bool PlNetRunner::RunInPostKernelHook(const pl_hook_params* params, const NetTexture& scalerSrc, NetTexture& output, std::string* error,
		const PostKernelOptions& opt)
	{
		if (!params || !params->tex || !scalerSrc.Valid())
		{
			if (error) *error = "POST_KERNEL: no hook texture or scaler source";
			return false;
		}
		if (!std::isfinite(opt.rangeScale) || !(opt.rangeScale > 0.0f) || !std::isfinite(opt.rangeOffset) ||
			!std::isfinite(opt.kr) || !std::isfinite(opt.kb) || !std::isfinite(opt.mulOut) || !std::isfinite(opt.mulSrc))
		{
			if (error) *error = "invalid PostKernelOptions range/luma parameters";
			return false;
		}
		const NetDeviceContext device = DeviceFromHook(params);
		// The picture is the destination rect's size at the texture origin (AdaptiveDownscale::Blending).
		const double dw = std::fabs(static_cast<double>(params->dst_rect.x1) - static_cast<double>(params->dst_rect.x0));
		const double dh = std::fabs(static_cast<double>(params->dst_rect.y1) - static_cast<double>(params->dst_rect.y0));
		if (!std::isfinite(dw) || !std::isfinite(dh) || dw < 1.0 || dh < 1.0 ||
			dw > static_cast<double>(params->tex->params.w) || dh > static_cast<double>(params->tex->params.h))
		{
			if (error) *error = "POST_KERNEL: the hook texture is smaller than the destination rect";
			return false;
		}
		const int w = static_cast<int>(dw);
		const int h = static_cast<int>(dh);
		if (w <= 0 || h <= 0 || params->tex->params.w < w || params->tex->params.h < h)
		{
			if (error) *error = "POST_KERNEL: the hook texture is smaller than the destination rect";
			return false;
		}
		NetTexture so;
		so.handle = const_cast<pl_tex_t*>(params->tex);
		so.width = params->tex->params.w;
		so.height = params->tex->params.h;
		so.components = params->tex->params.format->num_components;
		so.mul = opt.mulOut;
		so.rect[2] = static_cast<float>(w);
		so.rect[3] = static_cast<float>(h);
		NetTexture ss = scalerSrc;
		ss.mul = opt.mulSrc;
		int soW = 0, soH = 0, ssW = 0, ssH = 0;
		if (!so.ActiveSize(soW, soH))
		{
			if (error) *error = "SCALER_OUT: a fractional or out-of-range picture rect is not supported (exact copy impossible)";
			return false;
		}
		if (!ss.ActiveSize(ssW, ssH))
		{
			if (error) *error = "SCALER_SRC: a fractional or out-of-range picture rect is not supported (exact copy impossible)";
			return false;
		}
		if (!impl->params.skipSizeBypass && NeuralBypassForSize(ssW, ssH))
		{
			if (error) *error = "bypass: source above 3840x2160 (8K rule)";
			return false;
		}
		const bool unitRange = opt.rangeScale == 1.0f && opt.rangeOffset == 0.0f;
		if (so.components == 1 && ss.components == 1 && unitRange && !opt.clampToUnit)
		{
			NetRunInputs in;
			in.textures["SCALER_OUT"] = so;
			in.textures["SCALER_SRC"] = ss;
			return Run(device, in, output, error);
		}
		// RGB or range-scaled luma: convert to the trained luma range, run D on luma, apply the delta back.
		auto prepareHelper = [&](std::unique_ptr<PlNetRunner>& r, const char* text, const char* name) -> bool
		{
			if (r && r->OwnerGpu() == device.gpu) return true;
			if (r) { r->ForgetGpuHandles(); r.reset(); }
			ParseResult pr = ParseShaderText(text, name);
			if (!pr.ok)
			{
				if (error) *error = pr.error;
				return false;
			}
			std::unique_ptr<PlNetRunner> tmp(new PlNetRunner());
			NetPrepareParams pp;
			pp.intermediate = TexFormat::Rgba32f;
			pp.skipSizeBypass = true;
			// The helpers carry no fingerprint: prepared directly (they are VP's own passes).
			pr.package.fingerprint.intermediate = TexFormat::Rgba32f;
			if (!tmp->Prepare(device, pr.package, pp, error))
				return false;
			if (impl->renderKeyArmed)
				tmp->BeginRenderFrame(impl->armedRenderKey);
			r = std::move(tmp);
			return true;
		};
		auto makeLumaParams = [](const PostKernelOptions& opt)
		{
			return std::map<std::string, double>{ { "vp_kr", opt.kr }, { "vp_kb", opt.kb },
				{ "vp_range_scale", opt.rangeScale }, { "vp_range_offset", opt.rangeOffset } };
		};
		PostKernelOptions monoOpt = opt;
		monoOpt.kr = 1.0f;
		monoOpt.kb = 0.0f;

		NetTexture yOut, ySrc, yNet;
		if (so.components == 1 && unitRange)
		{
			yOut = so;
		}
		else
		{
			if (!prepareHelper(lumaRunner, kLumaFromRgbPass, "vp_luma_from_rgb"))
				return false;
			NetRunInputs in;
			in.textures["HOOKED"] = so;
			in.params = makeLumaParams(so.components == 1 ? monoOpt : opt);
			if (!lumaRunner->Run(device, in, yOut, error)) return false;
		}
		if (ss.components == 1 && unitRange)
		{
			ySrc = ss;
		}
		else
		{
			if (!prepareHelper(srcLumaRunner, kLumaFromRgbPass, "vp_luma_from_rgb_src"))
				return false;
			NetRunInputs in;
			in.textures["HOOKED"] = ss;
			in.params = makeLumaParams(ss.components == 1 ? monoOpt : opt);
			if (!srcLumaRunner->Run(device, in, ySrc, error)) return false;
		}
		if (so.components == 1 && unitRange && !opt.clampToUnit)
		{
			NetRunInputs in;
			in.textures["SCALER_OUT"] = so;
			in.textures["SCALER_SRC"] = ySrc;
			return Run(device, in, output, error);
		}
		{
			NetRunInputs in;
			in.textures["SCALER_OUT"] = yOut;
			in.textures["SCALER_SRC"] = ySrc;
			if (!Run(device, in, yNet, error)) return false;
		}
		NetRunInputs in;
		in.textures["HOOKED"] = so;
		in.textures["LUMA_BEFORE"] = yOut;
		in.textures["LUMA_AFTER"] = yNet;
		in.params["vp_delta_scale"] = 1.0 / static_cast<double>(opt.rangeScale);
		in.params["vp_clamp_unit"] = opt.clampToUnit ? 1.0 : 0.0;
		if (so.components == 1)
		{
			if (!prepareHelper(impl->monoDeltaRunner, kMonoLumaDeltaPass, "vp_mono_luma_delta"))
				return false;
			return impl->monoDeltaRunner->Run(device, in, output, error);
		}
		if (!prepareHelper(deltaRunner, kRgbLumaDeltaPass, "vp_rgb_luma_delta"))
			return false;
		return deltaRunner->Run(device, in, output, error);
	}

	bool PlNetRunner::Run(const NetDeviceContext& device, const NetRunInputs& in, NetTexture& output, std::string* error)
	{
		Impl& m = *impl;
		if (!m.prepared)
		{
			if (error) *error = "not prepared";
			return false;
		}
		const pl_dispatch dispatch = static_cast<pl_dispatch>(device.dispatch);
		if (static_cast<pl_gpu>(device.gpu) != m.gpu || !dispatch)
		{
			if (error) *error = "the call site's gpu is not the one the net was prepared on";
			return false;
		}
		const ResolvedInputs res = ResolveInputs(m.pkg, in, m.params.skipSizeBypass);
		if (!res.ok || res.bypass)
		{
			if (error) *error = res.bypass ? "bypass: " + res.reason : res.reason;
			return false;
		}

		// The timers' latest results are from earlier runs (queries are asynchronous).
		{
			uint64_t ns = 0;
			for (pl_timer t : m.timers)
			{
				uint64_t v = 0, q;
				while ((q = pl_timer_query(m.gpu, t)) != 0) v = q;   // drain: keep the most recent
				ns += v;
			}
			if (ns) RecordTiming(static_cast<double>(ns) * 1e-6);
		}

		if (m.renderKeyArmed)
		{
			m.paramSsboPool.BeginRenderFrame(m.armedRenderKey);
		}
		else
		{
			const Vpv::Hub::CurrentFrame cf = Vpv::Hub::ThisThreadFrame();
			if (cf.Valid() && cf.serial != 0u)
				m.paramSsboPool.BeginRenderFrame(cf.serial);
			else
				m.paramSsboPool.BeginFrame();
		}
		m.current.clear();
		m.currentMul.clear();
		for (const auto& kv : in.textures)
			if (kv.second.Valid())
			{
				pl_tex t = static_cast<pl_tex>(kv.second.handle);
				// A picture that occupies only part of its texture (a pooled hook texture, a crop): the
				// exported passes mirror at the TEXTURE edge, so the picture is copied to an exact-size
				// texture first. Fractional crops cannot be copied exactly: refused, visibly.
				if (kv.second.HasRect())
				{
					int aw = 0, ah = 0, x0 = 0, y0 = 0;
					if (!kv.second.ActiveSize(aw, ah, &x0, &y0) ||
						x0 < 0 || y0 < 0 || x0 + aw > t->params.w || y0 + ah > t->params.h)
					{
						if (error) *error = kv.first + ": a fractional or out-of-range picture rect is not supported (exact copy impossible)";
						return false;
					}
					const int x1 = x0 + aw, y1 = y0 + ah;
					if (x0 != 0 || y0 != 0 || x1 != t->params.w || y1 != t->params.h)
					{
						if (!(t->params.format->caps & PL_FMT_CAP_BLITTABLE))
						{
							if (error) *error = kv.first + ": its format cannot be copied to crop the picture rect";
							return false;
						}
						pl_tex& c = m.pool["@crop:" + kv.first];
						if (!c || c->params.w != aw || c->params.h != ah || c->params.format != t->params.format)
						{
							pl_tex_destroy(m.gpu, &c);
							pl_tex_params cp{};
							cp.w = aw;
							cp.h = ah;
							cp.format = t->params.format;
							cp.sampleable = true;
							cp.blit_dst = true;
							c = pl_tex_create(m.gpu, &cp);
						}
						if (!c)
						{
							if (error) *error = kv.first + ": crop texture creation failed";
							return false;
						}
						pl_tex_blit_params bp{};
						bp.src = t;
						bp.dst = c;
						bp.src_rc = { x0, y0, 0, x1, y1, 1 };
						bp.dst_rc = { 0, 0, 0, aw, ah, 1 };
						pl_tex_blit(m.gpu, &bp);
						t = c;
					}
				}
				m.current[kv.first] = t;
				m.currentMul[kv.first] = kv.second.mul;
			}
		for (const Impl::StageBind& sb : m.stageBinds)
		{
			const auto it = in.textures.find(sb.srcName);
			const auto curIt = m.current.find(sb.srcName);
			if (it == in.textures.end() || curIt == m.current.end())
			{
				if (error) *error = "no " + sb.srcName + " texture for the hooked stage " + sb.hook;
				return false;
			}
			m.current[sb.stageKey] = curIt->second;
			m.currentMul[sb.stageKey] = it->second.mul;
		}
		if (res.neighbourFallback)
		{
			const pl_tex hooked = m.current[m.hookedName];
			pl_fmt f = pl_find_named_fmt(m.gpu, FamilyName(m.params.intermediate, 2));
			if (!f) f = pl_find_named_fmt(m.gpu, FamilyName(m.params.intermediate, 4));
			if (!f)
			{
				if (error) *error = "no texture format for A_motion's zero mask";
				return false;
			}
			if (!m.zeroMask || m.zeroMask->params.w != hooked->params.w || m.zeroMask->params.h != hooked->params.h)
			{
				pl_tex_destroy(m.gpu, &m.zeroMask);
				std::vector<uint8_t> zeros(static_cast<size_t>(hooked->params.w) * hooked->params.h * f->texel_size, 0);
				pl_tex_params p{};
				p.w = hooked->params.w;
				p.h = hooked->params.h;
				p.format = f;
				p.sampleable = true;
				p.initial_data = zeros.data();
				m.zeroMask = pl_tex_create(m.gpu, &p);
			}
			if (!m.zeroMask)
			{
				if (error) *error = "A_motion's zero mask could not be created";
				return false;
			}
			m.current["VPNN_PREV"] = hooked;
			m.current["VPNN_NEXT"] = hooked;
			m.current["VPNN_MASK"] = m.zeroMask;
			m.currentMul["VPNN_PREV"] = m.currentMul["VPNN_NEXT"] = m.currentMul[m.hookedName];
			m.currentMul["VPNN_MASK"] = 1.0f;
		}

		for (size_t i = 0; i < m.pkg.passes.size(); ++i)
		{
			const auto fusedHere = m.layerAt.find(i);
			if (fusedHere != m.layerAt.end())
			{
				int result = RunFusedLayer(m.layers[fusedHere->second], m.fused[fusedHere->second], dispatch, m.timers[i], error);
				if (result < 0) return false;
				if (result > 0)
				{
					i = m.layers[fusedHere->second].passes.back();
					continue;
				}
				// result 0: the layer's sizes do not allow fusion this frame; run the exported passes.
			}
			const NetPass& pass = m.pkg.passes[i];
			Impl::PreparedPass& pp = m.preparedPasses[i];
			const bool isLast = i + 1 == m.pkg.passes.size();
			auto fail = [&](const std::string& why)
			{
				if (error) *error = m.pkg.name + ": pass " + std::to_string(i) + " '" + pass.desc + "': " + why;
				return false;
			};
			const auto hookedIt = m.current.find(pp.stageKey);
			const pl_tex hooked = hookedIt == m.current.end() ? nullptr : hookedIt->second;
			if (!hooked) return fail("hooked stage " + pass.hook + " not bound");
			int w = hooked->params.w, h = hooked->params.h;
			if (!pass.width.empty())
			{
				std::string err;
				if (!m.EvalSize(pp.widthExpr, pass.width, pass.hook, w, &err) ||
					!m.EvalSize(pp.heightExpr, pass.height, pass.hook, h, &err))
					return fail(err);
			}
			if (w <= 0 || h <= 0 || static_cast<uint32_t>(w) > m.gpu->limits.max_tex_2d_dim || static_cast<uint32_t>(h) > m.gpu->limits.max_tex_2d_dim) return fail("unsupported pass size");
			if (!pp.format) return fail("no usable texture format for this pass");

			// Resolve all bound input descriptors BEFORE acquiring `target` from `m.pool` so a
			// self-`//!SAVE` pass (e.g. `//!BIND X` + `//!SAVE X`) neither destroys its own bound
			// input on resize nor binds the same pl_tex simultaneously as SRV and RTV/UAV (NET-01).
			m.scratchDescs.clear();
			m.scratchMuls.clear();
			m.scratchBusyTex.clear();
			m.scratchAliasHeader.clear();
			for (size_t j = 0; j < pass.binds.size(); ++j)
			{
				const std::string& b = pass.binds[j];
				const pl_tex t = m.LookupPrecomputed(b, pp.bindStageKeys[j], pp.bindIsHooked[j]);
				if (!t) return fail("texture " + b + " not bound");
				const bool filterable = (t->params.format->caps & PL_FMT_CAP_LINEAR) != 0;
				if (!filterable && pp.bindUsesTex[j])
					return fail(b + " is sampled bilinearly (" + b + "_tex) but its format is not linear-filterable");
				const char* existingName = nullptr;
				for (const pl_shader_desc& existing : m.scratchDescs)
				{
					if (existing.desc.type == PL_DESC_SAMPLED_TEX && existing.binding.object == t)
					{
						existingName = existing.desc.name;
						break;
					}
				}
				if (existingName != nullptr)
					m.scratchAliasHeader += "#define " + pp.bindRawNames[j] + " " + existingName + "\n";
				else
					m.scratchDescs.push_back(VpvGpu::Sampled(pp.bindRawNames[j].c_str(), t, filterable));
				m.scratchMuls.push_back(m.MulOfPrecomputed(b, pp.bindStageKeys[j], pp.bindIsHooked[j]));
				m.scratchBusyTex.push_back(t);
			}
			const pl_tex target = m.AcquireOutputTexture(pp.poolKey, w, h, pp.format, pass.IsCompute(),
				m.scratchBusyTex.data(), m.scratchBusyTex.size());
			if (!target) return fail("texture creation failed");
			if (pass.IsCompute())
				m.scratchDescs.push_back(VpvGpu::Storage("out_image", target));
			m.scratchVars.clear();
			const float outSize[2] = { static_cast<float>(w), static_cast<float>(h) };
			pl_shader_var sv{};
			sv.var = pl_var_vec2("vpnn_out_size");
			sv.data = outSize;
			m.scratchVars.push_back(sv);
			for (size_t k : pp.usedParamIndices)
			{
				const NetParam& prm = m.pkg.params[k];
				const auto pv = in.params.find(prm.name);
				double val = pv != in.params.end() ? pv->second : prm.defaultValue;
				if (!std::isfinite(val)) return fail("non-finite parameter '" + prm.name + "'");
				if (prm.hasMinimum && val < prm.minimum) val = prm.minimum;
				if (prm.hasMaximum && val > prm.maximum) val = prm.maximum;
				pl_shader_var v{};
				if (prm.isInt)
				{
					const double rounded = std::round(val);
					if (!std::isfinite(rounded) ||
						rounded < static_cast<double>((std::numeric_limits<int>::min)()) ||
						rounded > static_cast<double>((std::numeric_limits<int>::max)()))
						return fail("integer parameter '" + prm.name + "' out of range");
					m.scratchIvals[k] = static_cast<int>(rounded);
					v.var = pl_var_int(prm.name.c_str());
					v.data = &m.scratchIvals[k];
				}
				else
				{
					m.scratchFvals[k] = static_cast<float>(val);
					v.var = pl_var_float(prm.name.c_str());
					v.data = &m.scratchFvals[k];
				}
				m.scratchVars.push_back(v);
			}
			if (isLast && m.params.outputScale != 1.0f && pass.IsCompute())
				return fail("an output scale needs a fragment output pass");
			const std::string& fullHeader = pp.FullHeader(m.scratchMuls);
			const char* headerPtr = fullHeader.c_str();
			if (!m.scratchAliasHeader.empty())
			{
				m.scratchFullHeader.clear();
				m.scratchFullHeader.reserve(m.scratchAliasHeader.size() + fullHeader.size());
				m.scratchFullHeader += m.scratchAliasHeader;
				m.scratchFullHeader += fullHeader;
				headerPtr = m.scratchFullHeader.c_str();
			}
			const VpvGpu::PassStatus st = pass.IsCompute()
				? VpvGpu::PassDetailedWithParamSsboOverflow(m.gpu, dispatch, m.paramSsboPool, pass.desc.c_str(), headerPtr, "hook();",
					m.scratchDescs.data(), static_cast<int>(m.scratchDescs.size()), m.scratchVars.data(), static_cast<int>(m.scratchVars.size()),
					(w + pass.computeX - 1) / pass.computeX, (h + pass.computeY - 1) / pass.computeY,
					0, pass.computeX, pass.computeY, m.timers[i], w, h)
				: VpvGpu::PassFragmentDetailedWithParamSsboOverflow(m.gpu, dispatch, m.paramSsboPool, target, pass.desc.c_str(), headerPtr,
					(isLast && m.params.outputScale != 1.0f) ? m.scaledOutputBody.c_str() : "color = hook();",
					m.scratchDescs.data(), static_cast<int>(m.scratchDescs.size()), m.scratchVars.data(), static_cast<int>(m.scratchVars.size()),
					m.timers[i]);
			if (st == VpvGpu::PassStatus::BeginFailed) return fail("pl_dispatch_begin failed");
			if (st == VpvGpu::PassStatus::ShaderRejected) return fail("pl_shader_custom refused the pass (compute or shared memory unsupported?)");
			if (st != VpvGpu::PassStatus::Ok) return fail("dispatch failed (shader compile or execution)");
			if (pass.save.empty())
			{
				m.current[pp.stageKey] = target;
				m.currentMul[pp.stageKey] = 1.0f;
				if (isLast)
				{
					m.outputKey = pp.stageKey;
					m.current["@output"] = target;
				}
			}
			else
			{
				m.current[pass.save] = target;
				m.currentMul[pass.save] = 1.0f;
			}
		}
		const pl_tex out = m.current[m.outputKey];
		output = NetTexture();
		output.handle = const_cast<pl_tex_t*>(out);
		output.width = out->params.w;
		output.height = out->params.h;
		output.components = out->params.format->num_components;
		output.format = m.params.output == TexFormat::R16Unorm ? TexFormat::R16Unorm : (output.components == 1 ? TexFormat::R32f : TexFormat::Rgba32f);
		return true;
	}
}
