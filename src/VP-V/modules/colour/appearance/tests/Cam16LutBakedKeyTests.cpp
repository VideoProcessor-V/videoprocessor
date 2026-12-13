// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P6-CAM16 (SCO-C-1) red contract, part 1 (builds against the old cache API):
//  - the LUT cache key holds only what the 33^3 bake reads. apx_strength, apx_veil, apx_screen_nits and apx_knee
//    (indices 20, 21, 22, 28) are applied per pixel after the lookup, so changing them must not change the key;
//    every one of the other 44 uniforms still must (negative control, 1 float ulp each);
//  - the appearance status line (Config / Ctrl+I) carries a rebakes-per-second field.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		// The four uniforms the shader applies after the LUT lookup (Cam16LutCache.cpp bake skips exactly these).
		const char* const kPerPixelNames[4] = { "apx_strength", "apx_veil", "apx_screen_nits", "apx_knee" };

		bool IsPerPixelName(const char* name)
		{
			for (const char* n : kPerPixelNames)
				if (std::strcmp(n, name) == 0)
					return true;
			return false;
		}

		std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		// A list with every one of the 48 uniforms at a realistic, non-default value (trim, toe, BT.1886, sensor room).
		AppearanceStage::Decision ActiveDecision()
		{
			AppearanceStage::Inputs in;
			in.on = true;
			in.strength = 0.85;
			in.room.room = RoomLight::Room::Auto;
			in.record.smoothedLux = 14.0;
			in.record.valid = true;
			in.recordAvailable = true;
			in.screenWhiteNits = 64.0;
			in.trimApplied = true;
			in.trimTargetNits = 150.0;
			in.trimSaturationGain = 1.25;
			in.toeKnee = 0.20;
			in.transferKind = 1;
			in.transferParam = 0.05;
			RoomLight::Smoother s;
			return AppearanceStage::Decide(in, s);
		}

		double OneFloatUlpUp(double v)
		{
			const float f = static_cast<float>(v);
			return static_cast<double>(std::nextafterf(f, f >= 0.0f ? f + 1.0f : f - 1.0f));
		}

		// The rebakes-per-second field: the word "rebake" with a number (immediately before or after "rebake") and a per-second unit ("/s" or "per second").
		bool HasRebakesPerSecondField(const std::string& status)
		{
			std::string lower(status);
			std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			const size_t at = lower.find("rebake");
			if (at == std::string::npos)
				return false;
			size_t clauseStart = lower.find_last_of(";:[", at);
			clauseStart = (clauseStart == std::string::npos) ? 0u : (clauseStart + 1u);
			const std::string clause = lower.substr(clauseStart);
			const std::string tail = lower.substr(at);
			const bool unit = tail.find("/s") != std::string::npos || tail.find("per second") != std::string::npos;
			const bool number = std::any_of(clause.begin(), clause.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
			return unit && number;
		}
	}

	TEST_CLASS(P6Cam16LutBakedKeyTests)
	{
	public:
		// Old code: the key holds all 48 bit patterns, so a change of any per-pixel uniform invalidates it -> FAILS.
		TEST_METHOD(P6Cam16_KeyIgnoresTheFourPerPixelUniformsAndKeepsEveryBakedOne)
		{
			const AppearanceStage::Decision d = ActiveDecision();
			Assert::IsTrue(d.active);
			const AppearanceStage::ParameterList& base = d.parameters;
			Assert::AreEqual(AppearanceStage::LutCacheKey::kParamCount, base.size());
			// The pinned slots of the four per-pixel uniforms (spec: indices 20, 21, 22, 28).
			Assert::AreEqual(std::string("apx_strength"), std::string(base[20].first));
			Assert::AreEqual(std::string("apx_veil"), std::string(base[21].first));
			Assert::AreEqual(std::string("apx_screen_nits"), std::string(base[22].first));
			Assert::AreEqual(std::string("apx_knee"), std::string(base[28].first));

			const Cam16LutCache::Key baseKey = Cam16LutCache::KeyFromParameters(base, 3u);
			Assert::IsTrue(baseKey.valid);

			size_t perPixelSeen = 0;
			size_t bakedSeen = 0;
			for (size_t idx = 0; idx < base.size(); ++idx)
			{
				const std::wstring name = Wide(base[idx].first);
				AppearanceStage::ParameterList ulp = base;
				ulp[idx].second = OneFloatUlpUp(base[idx].second);
				Assert::IsTrue(ulp[idx].second != base[idx].second, (L"1-ulp step was a no-op at " + name).c_str());
				AppearanceStage::ParameterList reversedUlp(ulp.rbegin(), ulp.rend());   // the by-name (out-of-order) path too
				const Cam16LutCache::Key ulpKey = Cam16LutCache::KeyFromParameters(ulp, 3u);
				const Cam16LutCache::Key revKey = Cam16LutCache::KeyFromParameters(reversedUlp, 3u);
				Assert::IsTrue(ulpKey.valid && revKey.valid, (L"complete list must stay valid: " + name).c_str());

				if (IsPerPixelName(base[idx].first))
				{
					++perPixelSeen;
					Assert::IsTrue(Cam16LutCache::KeyEqual(baseKey, ulpKey),
						(L"per-pixel uniform " + name + L" is not baked: a 1-ulp change must keep the key").c_str());
					Assert::IsTrue(Cam16LutCache::KeyEqual(baseKey, revKey),
						(L"per-pixel uniform " + name + L" (by-name path) must keep the key").c_str());
					// A large settings-sized change too (v -> 0.9 v + 0.55 for v >= 0; the assert below proves it moved).
					AppearanceStage::ParameterList big = base;
					big[idx].second = base[idx].second * 0.5 + 0.15 + (std::fabs(base[idx].second) + 1.0) * 0.4;
					Assert::IsTrue(static_cast<float>(big[idx].second) != static_cast<float>(base[idx].second));
					Assert::IsTrue(Cam16LutCache::KeyEqual(baseKey, Cam16LutCache::KeyFromParameters(big, 3u)),
						(L"a large change of per-pixel uniform " + name + L" must keep the key").c_str());
				}
				else
				{
					// Negative control: every baked uniform still invalidates at 1 float ulp, on both lookup paths.
					++bakedSeen;
					Assert::IsFalse(Cam16LutCache::KeyEqual(baseKey, ulpKey),
						(L"baked uniform " + name + L": a 1-ulp change must change the key").c_str());
					Assert::IsFalse(Cam16LutCache::KeyEqual(baseKey, revKey),
						(L"baked uniform " + name + L" (by-name path): a 1-ulp change must change the key").c_str());
				}
			}
			Assert::AreEqual(size_t{ 4 }, perPixelSeen);
			Assert::AreEqual(size_t{ 44 }, bakedSeen);

			// All four per-pixel uniforms changed at once: still the same key. A device change still invalidates.
			AppearanceStage::ParameterList allFour = base;
			allFour[20].second = 0.30;
			allFour[21].second = base[21].second * 4.0 + 0.01;
			allFour[22].second = base[22].second + 37.0;
			allFour[28].second = 0.05;
			Assert::IsTrue(Cam16LutCache::KeyEqual(baseKey, Cam16LutCache::KeyFromParameters(allFour, 3u)));
			Assert::IsFalse(Cam16LutCache::KeyEqual(baseKey, Cam16LutCache::KeyFromParameters(allFour, 4u)),
				L"a device epoch change must still invalidate the key");
		}

		// T2-P2-2: KeyFromParameters canonicalises -0.0f == +0.0f and rejects NaN/Inf, duplicate names, and size != 48.
		TEST_METHOD(KeyCanonicalisesSignedZeroAndRejectsNonFiniteOrDuplicateParameters)
		{
			const AppearanceStage::Decision d = ActiveDecision();
			AppearanceStage::ParameterList posZero = d.parameters;
			AppearanceStage::ParameterList negZero = d.parameters;
			posZero[24].second = +0.0; // apx_pq (baked)
			negZero[24].second = -0.0;
			const Cam16LutCache::Key kPos = Cam16LutCache::KeyFromParameters(posZero, 5u);
			const Cam16LutCache::Key kNeg = Cam16LutCache::KeyFromParameters(negZero, 5u);
			AppearanceStage::ParameterList revNeg(negZero.rbegin(), negZero.rend());
			const Cam16LutCache::Key kRevNeg = Cam16LutCache::KeyFromParameters(revNeg, 5u);
			Assert::IsTrue(kPos.valid && kNeg.valid && kRevNeg.valid);
			Assert::IsTrue(Cam16LutCache::KeyEqual(kPos, kNeg), L"-0.0f and +0.0f must produce identical baked keys");
			Assert::IsTrue(Cam16LutCache::KeyEqual(kPos, kRevNeg), L"by-name path must also canonicalise -0.0f");

			AppearanceStage::ParameterList withNan = d.parameters;
			withNan[3].second = std::numeric_limits<double>::quiet_NaN();
			Assert::IsFalse(Cam16LutCache::KeyFromParameters(withNan, 5u).valid, L"NaN parameter must be rejected");

			AppearanceStage::ParameterList withInf = d.parameters;
			withInf[47].second = std::numeric_limits<double>::infinity();
			Assert::IsFalse(Cam16LutCache::KeyFromParameters(withInf, 5u).valid, L"Inf parameter must be rejected");

			AppearanceStage::ParameterList extraDup = d.parameters;
			extraDup.push_back(d.parameters[0]); // size == 49
			Assert::IsFalse(Cam16LutCache::KeyFromParameters(extraDup, 5u).valid, L"size != 48 must be rejected");

			AppearanceStage::ParameterList sameSizeDup = d.parameters;
			sameSizeDup[47].first = sameSizeDup[0].first; // size == 48 with duplicate apr_dc_r and missing apx_hunt_scale
			Assert::IsFalse(Cam16LutCache::KeyFromParameters(sameSizeDup, 5u).valid, L"duplicate parameter name must be rejected");
		}

		// Old code: the status line is the decision's sentence (plus a fallback note); no rebake rate -> FAILS.
		BEGIN_TEST_METHOD_ATTRIBUTE(P6Cam16_AppearanceStatusLineCarriesARebakesPerSecondField)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P6Cam16_AppearanceStatusLineCarriesARebakesPerSecondField)
		{
			// Matcher controls: a line with the field passes; the old sentence and a bare "rebake" word do not.
			Assert::IsTrue(HasRebakesPerSecondField("appearance on: room: sensor; LUT rebakes 0.4/s, baked key age 2.5 s"));
			Assert::IsTrue(HasRebakesPerSecondField("appearance on: room: sensor; 3 rebakes per second"));
			Assert::IsTrue(HasRebakesPerSecondField("appearance on: room: sensor [3D LUT: 0.4 rebakes/s, baked key 0 s old]"));
			Assert::IsFalse(HasRebakesPerSecondField("appearance on: room: sensor (screen white not measured)"));
			Assert::IsFalse(HasRebakesPerSecondField("appearance on: rebake pending"));

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			CustomHookChain::Loader loader;
			loader.read = [](const std::string& file, std::string& src, std::string&) {
				src = LoadBundledShader(file.c_str());
				return !src.empty();
			};
			loader.parse = [gpu](const std::string& src) {
				return pl_mpv_user_shader_parse(gpu, src.data(), src.size());
			};
			loader.destroy = [](const pl_hook*& h) {
				if (h) pl_mpv_user_shader_destroy(&h);
			};
			DvHostStage hostStage(loader, [](const char*, const std::string&) {}, [](const char*) {});

			AppearanceStage::Inputs in;
			in.on = true;
			in.sourceSdr = true;
			in.screenWhiteNits = 48.0;
			in.room.room = RoomLight::Room::Auto;
			in.recordAvailable = true;
			in.record.valid = true;
			in.record.smoothedLux = 10.0;
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 16; tv.outputHeight = 16; tv.sourceWidth = 16; tv.sourceHeight = 16;

			// A few frames of a slewing room (target well above the start so the smoother slews), one cut at the start.
			std::string oldSentence;
			for (int frame = 0; frame < 6; ++frame)
			{
				in.now = 0.5 * frame;
				in.record.smoothedLux = frame == 0 ? 10.0 : 30.0;
				const AppearanceStage::Decision d = hostStage.PrepareAppearance(in, tv, 1, gpu);
				Assert::IsTrue(d.active);
				Assert::IsNotNull(hostStage.AppearanceLut().Texture(), L"the LUT must exist while appearance acts");
				hostStage.FinishAppearance(1);
				oldSentence = d.status;
			}
			const std::string status = hostStage.AppearanceStatus();
			Assert::IsFalse(HasRebakesPerSecondField(oldSentence), L"control: the decision sentence alone has no rebake field");
			Assert::IsTrue(HasRebakesPerSecondField(status),
				(L"appearance status line lacks a rebakes-per-second field: " + Wide(status)).c_str());
			Assert::IsTrue(HasRebakesPerSecondField(hostStage.AppearanceStatusShown()),
				L"the Ctrl+I copy of the status line must carry the same field");
			hostStage.ReleaseHooks();
		}
	};
}
