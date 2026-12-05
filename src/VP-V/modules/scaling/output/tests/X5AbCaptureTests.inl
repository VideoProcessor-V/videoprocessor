// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// X5AbCaptureTests: the before/after capture of FIX-X5-CUT-P4 (owner: the A/B must exist before the fix lands).
// Included inside namespace VideoProcessorTest by AdaptiveScalingOneAxisMotionTests.cpp. The SAME text is committed on the base
// (integ 2e77256c7, private mean-step cut) and on the tip (P4 + U7 cut event); only `VP_X5AB_SIDE` differs at run time.
//
// Runs only when VP_X5AB_LIST names a list file; otherwise it passes without doing anything (no GPU needed for the CPU run).
// One list line per case:  case|raw rgb24 file|w|h|out w|out h|transfer gamma22/pq|light gamma/linear|frames
// Output (all under VP_X5AB_OUT): <side>.csv (one row per frame) and <case>-<side>.y10 (sampled 10-bit luma of the output, every
// 2nd pixel in x and y, uint16 little endian, frame after frame). Frames are 8-bit RGB from ffmpeg (tools/x5ab-extract.ps1).
// Cut column: tip = the verdict the module used, read from the SCENE PRODUCT (C5, audit x5dup MUST 1/2: FrameAnalysis::Scene
// groups produced by the shared U7 law VpUnit::CutFadeJudge::CutTracker over this clip's P4 records, sealed in frame order and
// delivered as SkeletonModule::FillScene delivers them for contiguous frames: a confirmed cut goes out once, with the group of the
// frame after it, cutLate; the module reads them through AdaptiveDownscale::VerdictFromScene, the production rule); base = the old
// rule re-derived from Stats.meanLuma (|step| > 20 codes). The harness models only the skeleton's delivery (no lane, no store; the
// real stage with the memo and store bound is gate B-S3) and no fade law (x5dup never snaps on a fade).
// Every row is one source-frame ADVANCE, so cut=1 on a row is one grain-term snap (the per-consumer reset impact of a cut verdict).
// cut_state (owner-intent fix 2026-11-15: false cuts are counted, not only misses): tip = first (no previous advanced frame: a cut
// by definition, never scored as a true or a false cut), known (the frame's scene group was read), unavailable (no verdict, no
// snap) or unasked (the module did not ask: a harness fault); base = derived. cut_here / confirmed = the frame's OWN U7 verdict in
// its group after the run (confirmed by the next frame; the last frame stays provisional), cut_late = the snap delivered a cut of an
// earlier frame; base: '-'. Rows are written when a clip ends (cut_here is final then). A short clip fails the case.
// The before side must run THIS text too (carry this file's commit onto the before branch). Scoring is not done here:
// tools/x5ab-score.ps1 reads both sides' CSVs, the list file and a hand-marked truth list (tests/README.md, "X5 cut A/B").
// gpu_ms is wall time of one render plus pl_gpu_finish (includes the upload); VRAM is not measured by this harness.
// Hardware GPU only: set VP_TEST_GPU=hardware.

	namespace X5AbSupport
	{
		// _dupenv_s, as the other VP tests read the environment (std::getenv is C4996 under the test project's warnings-as-errors).
		// Returns whether the variable is set; value receives its text.
		inline bool Env(const char* name, std::string& value)
		{
			char* v = nullptr;
			size_t n = 0;
			const bool set = _dupenv_s(&v, &n, name) == 0 && v != nullptr;
			value = set ? std::string(v) : std::string();
			std::free(v);
			return set;
		}

		struct CaseLine
		{
			std::string name, raw, transfer, light;
			int w = 0, h = 0, ow = 0, oh = 0, frames = 0;
		};

		inline std::vector<CaseLine> ParseList(const std::string& path)
		{
			std::vector<CaseLine> cases;
			std::ifstream in(path);
			std::string line;
			while (std::getline(in, line))
			{
				if (line.empty() || line[0] == '#') continue;
				std::vector<std::string> f;
				size_t b = 0;
				for (;;)
				{
					const size_t e = line.find('|', b);
					f.push_back(line.substr(b, e == std::string::npos ? std::string::npos : e - b));
					if (e == std::string::npos) break;
					b = e + 1;
				}
				if (f.size() < 9) continue;
				CaseLine c;
				c.name = f[0]; c.raw = f[1];
				c.w = std::atoi(f[2].c_str()); c.h = std::atoi(f[3].c_str());
				c.ow = std::atoi(f[4].c_str()); c.oh = std::atoi(f[5].c_str());
				c.transfer = f[6]; c.light = f[7]; c.frames = std::atoi(f[8].c_str());
				cases.push_back(c);
			}
			return cases;
		}

		inline uint64_t Fnv1a(const void* data, size_t bytes, uint64_t h = 1469598103934665603ull)
		{
			const uint8_t* p = static_cast<const uint8_t*>(data);
			for (size_t i = 0; i < bytes; ++i) { h ^= p[i]; h *= 1099511628211ull; }
			return h;
		}

#ifdef X5AB_TIP_CUT
		// The scene product of one clip: U7's CutTracker (the shared law, unchanged) pushed once per frame in order, and the groups the
		// skeleton's seal writes for contiguous frames with no look-ahead (SkeletonModule::FillScene): the frame's provisional verdict
		// (cutHere, confirmed), rewritten when the next frame confirms it; the delivered `cut` once per confirmed cut: now when the
		// verdict is final at once (the no-grid pair-law fallback), else with the next frame's group (cutLate). No classification here.
		struct SceneProductModel
		{
			VpUnit::CutFadeJudge::CutTracker tracker;
			std::map<uint64_t, FrameAnalysis::Scene> groups;
			std::map<uint64_t, bool> delivered;   // cut frames already delivered (exactly once per cut)

			void Seal(uint64_t seq, const VpLaneProducts::SourceStatsRecord& rec)
			{
				FrameAnalysis::Scene s;
				s.origin = FrameAnalysis::SceneOrigin::Vp;
				const auto done = tracker.Push(seq, rec);   // the CONFIRMED verdict of the previous frame (known = false: none)
				if (done.known)
				{
					const auto it = groups.find(done.seq);
					if (it != groups.end() && !it->second.confirmed)
					{
						it->second.cutHere = done.cut;
						it->second.flash = done.flash;
						it->second.cutPossible = done.candidate;
						it->second.cutStrength = done.strength;
						it->second.confirmed = true;
					}
					if (done.cut && !delivered[done.seq])
					{
						delivered[done.seq] = true;
						s.cut = true;
						s.cutLate = true;
					}
				}
				const auto own = tracker.Provisional();
				s.cutHere = own.cut;
				s.flash = own.flash;
				s.cutPossible = own.candidate;
				s.cutStrength = own.strength;
				s.confirmed = own.confirmed;
				if (own.known && own.confirmed && own.cut && !delivered[seq])
				{
					delivered[seq] = true;
					s.cut = true;   // final at once: delivered with its own group (cut = now || late, one snap)
				}
				groups[seq] = s;
			}

			bool Read(uint64_t seq, FrameAnalysis::Scene& scene) const
			{
				const auto it = groups.find(seq);
				if (it == groups.end())
					return false;
				scene = it->second;
				return true;
			}
		};
#endif
	}

	TEST_CLASS(X5AbCaptureTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(X5AbCaptureClips)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(X5AbCaptureClips)
		{
			std::string listEnv, outDir, side;
			const bool optedIn = HardwarePrerequisites::BenchOptedIn() &&
				X5AbSupport::Env("VP_X5AB_LIST", listEnv) && !listEnv.empty();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"X5AbCaptureClips", optedIn, "set VP_TEST_BENCH=1 and VP_X5AB_LIST"))
				return;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"X5AbCaptureClips", ExtendedRangeGpuProbe::OnHardwareGpu(), "VP_TEST_GPU=hardware required"))
				return;
			const bool outSet = X5AbSupport::Env("VP_X5AB_OUT", outDir);
			const bool sideSet = X5AbSupport::Env("VP_X5AB_SIDE", side);
			Assert::IsTrue(outSet && sideSet, L"VP_X5AB_OUT and VP_X5AB_SIDE are required with VP_X5AB_LIST");
			const auto cases = X5AbSupport::ParseList(listEnv);
			Assert::IsFalse(cases.empty(), L"the list has no cases");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch, L"dispatch creation failed");
			const std::string source = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(source.empty());
			const pl_hook* ssim = pl_mpv_user_shader_parse(gpu, source.data(), source.size());
			Assert::IsNotNull(ssim);
			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt lumaFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt p10gFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(srcFmt && lumaFmt && p10gFmt && dstFmt, L"no 8-bit source, luma, RGBA32F P10g, or 16-bit target format");

			std::ofstream csv(outDir + "\\" + side + ".csv", std::ios::app);
			Assert::IsTrue(csv.good(), L"cannot open the CSV");
			// SW-SCALE S04 N2: module_grain_scale = the module's own AdaptiveDownscale::Stats::grainScale, logged next to the
			// test's per-block recomputation (grain_scale) instead of being overwritten by it. Appended last: the scorer
			// (tools/x5ab-score.ps1) reads columns by name.
			csv << "case,side,frame,seq,valid,grain_scale,mean_w,mean_luma,cut,cut_rule,cut_state,cut_here,confirmed,cut_late,hash64,gpu_ms,"
				"module_grain_scale\n";

			for (const auto& c : cases)
			{
				std::ifstream raw(c.raw, std::ios::binary);
				Assert::IsTrue(raw.good(), L"cannot open a raw clip");
				std::ofstream dump(outDir + "\\" + c.name + "-" + side + ".y10", std::ios::binary);

				AdaptiveDownscale::Module module;
				GrainSplit::Gpu::Splitter splitter;
				pl_tex p10gTex = nullptr;
				uint64_t sequence = 0;
				std::map<uint64_t, int> tipCut;   // sequence -> cut flag the module was given (tip only)
				std::map<uint64_t, const char*> tipState;   // sequence -> first / known / unavailable (tip only)
				std::map<uint64_t, int> tipLate;   // sequence -> the snap delivered an earlier frame's cut (tip only)
				std::vector<std::string> rows;   // written when the clip ends (cut_here / confirmed are final then)
				std::vector<uint64_t> rowSeqs;
#ifdef X5AB_TIP_CUT
				X5AbSupport::SceneProductModel scene;
				std::map<uint64_t, std::vector<uint8_t>> p4Bytes;
				VpSkeleton::SkeletonMemo aplMemo;
				aplMemo.SetKeepFrames(8);
				{
					VpSkeleton::OwnerFill fill;
					fill.fill = [&p4Bytes](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out)
					{
						const auto it = p4Bytes.find(req.seq);
						if (it == p4Bytes.end())
							return false;
						out.bytes = it->second;
						return true;
					};
					Assert::IsTrue(aplMemo.RegisterOwnerFill(VpSkeleton::kP4SourceStats, VpSkeleton::AcquireForm::Cpu,
						VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP4SourceStats), fill) == VpSkeleton::SkeletonMemo::Registration::Registered);
				}
				module.SetCutSource([&](uint64_t prev, uint64_t seq)
				{
					// The production read rule (AdaptiveDownscaleCut.h) over the modelled groups; reach = a default store ring.
					AdaptiveDownscale::CutVerdict v = AdaptiveDownscale::VerdictFromScene(prev, seq,
						[&scene](uint64_t s, FrameAnalysis::Scene& g) { return scene.Read(s, g); },
						FrameAnalysis::RingDepth(4, 4), "harness: no scene group for frame " + std::to_string(seq));
					AdaptiveDownscale::ReadAplFromMemo(aplMemo, seq, v);
					tipCut[seq] = v.cut ? 1 : 0;
					tipLate[seq] = v.cutLate ? 1 : 0;
					tipState[seq] = v.state != AdaptiveDownscale::CutVerdict::State::Known ? "unavailable" : (v.first ? "first" : "known");
					return v;
				});
#endif
				AdaptiveDownscale::Settings st;
				const bool pq = c.transfer == "pq";
				std::vector<uint8_t> rgb(static_cast<size_t>(c.w) * c.h * 3), rgba(static_cast<size_t>(c.w) * c.h * 4, 255);
				std::vector<uint8_t> luma8(static_cast<size_t>(c.w) * c.h, 0);
				std::vector<uint16_t> half(static_cast<size_t>(c.w / 2) * (c.h / 2));
				float prevMean = -1.0f;
				double minGrainScale = 2.0, maxGrainScale = -1.0;
				int framesRecomputed = 0, framesAtFloor = 0;
				double minFrameLuma = 1e9, maxFrameLuma = -1.0;
				for (int f = 0; f < c.frames; ++f)
				{
					raw.read(reinterpret_cast<char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
					// A short clip fails the case (audit x5dup MUST 2: rows must equal the list's frame count; no silent truncation).
					Assert::IsTrue(raw.gcount() == static_cast<std::streamsize>(rgb.size()), L"short clip: fewer frames than the list says");
					double sumLuma8 = 0.0;
					for (size_t i = 0, n = static_cast<size_t>(c.w) * c.h; i < n; ++i)
					{
						const uint8_t r = rgb[i * 3 + 0], g8 = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
						rgba[i * 4 + 0] = r;
						rgba[i * 4 + 1] = g8;
						rgba[i * 4 + 2] = b;
						const double yv = 0.2126 * r + 0.7152 * g8 + 0.0722 * b;
						luma8[i] = static_cast<uint8_t>(std::lround(yv));
						sumLuma8 += yv;
					}
					const double frameMeanLuma8 = sumLuma8 / static_cast<double>(static_cast<size_t>(c.w) * c.h);
#ifdef X5AB_TIP_CUT
					{
						const int hw = c.w / 2, hh = c.h / 2;
						for (int y = 0; y < hh; ++y)
							for (int x = 0; x < hw; ++x)
							{
								double acc = 0.0;
								for (int dy = 0; dy < 2; ++dy)
									for (int dx = 0; dx < 2; ++dx)
									{
										const uint8_t* p = &rgb[(static_cast<size_t>(2 * y + dy) * c.w + 2 * x + dx) * 3];
										acc += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
									}
								half[static_cast<size_t>(y) * hw + x] = static_cast<uint16_t>(std::lround(acc / 4.0 * 257.0));
							}
						uint8_t buf[VpUnit::SourceStats::kRecordBytes] = {};
						VpLaneProducts::SourceStatsRecord rec;
						Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), hw, hh, buf, sizeof(buf)), L"P4 record compute");
						Assert::IsTrue(VpUnit::SourceStats::ReadRecord(buf, sizeof(buf), &rec), L"P4 record read");
						p4Bytes[sequence + 1].assign(buf, buf + sizeof(buf));
						aplMemo.OnSeal(sequence + 1);
						scene.Seal(sequence + 1, rec);   // the frame's seal (before it renders): its scene group is published
					}
#endif
					// SC-05 / MEDIUM #13: produce live kP10gGrainLevel (GrainSplit::Gpu + GrainSplit::LevelGpu) using
					// resolution-derived B = RegionEvidence::BlockSizeFor(c.h) and scale = B / 16.0 (1.0 at 1080p, 2.0 at 4K).
					const int grainBlockPx = RegionEvidence::BlockSizeFor(c.h);
					const double grainScale = static_cast<double>(grainBlockPx) / 16.0;
					pl_tex_params lp{};
					lp.w = c.w; lp.h = c.h; lp.format = lumaFmt; lp.sampleable = true; lp.initial_data = luma8.data();
					pl_tex lumaTex = pl_tex_create(gpu, &lp);
					Assert::IsNotNull(lumaTex, L"P10g luma upload failed");
					Assert::IsTrue(splitter.Compute(gpu, dispatch, lumaTex, 0, 1.0 / 255.0, grainScale, grainBlockPx),
						L"GrainSplit::Gpu::Splitter::Compute failed in X5AbCaptureClips");
					const GrainSplit::Gpu::Frame& gs = splitter.Out();
					if (!p10gTex || p10gTex->params.w != gs.bw || p10gTex->params.h != gs.bh)
					{
						pl_tex_params gp{};
						gp.w = gs.bw; gp.h = gs.bh; gp.format = p10gFmt; gp.sampleable = true; gp.storable = true; gp.host_readable = true;
						Assert::IsTrue(pl_tex_recreate(gpu, &p10gTex, &gp), L"P10g output texture creation failed");
					}
					{
						std::vector<pl_shader_desc> descs;
						GrainSplit::Gpu::BindView(gs, descs);
						pl_shader_desc outDesc{};
						outDesc.desc.name = "gv_out";
						outDesc.desc.type = PL_DESC_STORAGE_IMG;
						outDesc.desc.access = PL_DESC_ACCESS_WRITEONLY;
						outDesc.binding.object = p10gTex;
						descs.push_back(outDesc);
						const std::string hdr = GrainSplit::LevelGpu::HeaderGlsl(gs);
						pl_custom_shader cs{};
						cs.description = "X5Ab P10g grain level";
						cs.header = hdr.c_str();
						cs.body = GrainSplit::LevelGpu::kBodyGlsl;
						cs.input = PL_SHADER_SIG_NONE;
						cs.output = PL_SHADER_SIG_NONE;
						cs.descriptors = descs.data();
						cs.num_descriptors = static_cast<int>(descs.size());
						cs.compute = true;
						cs.compute_group_size[0] = GrainSplit::LevelGpu::kGroupEdge;
						cs.compute_group_size[1] = GrainSplit::LevelGpu::kGroupEdge;
						pl_shader sh = pl_dispatch_begin(dispatch);
						Assert::IsTrue(pl_shader_custom(sh, &cs), L"P10g custom shader build failed");
						pl_dispatch_compute_params cp{};
						cp.shader = &sh;
						cp.dispatch_size[0] = gs.bw;
						cp.dispatch_size[1] = gs.bh;
						cp.dispatch_size[2] = 1;
						Assert::IsTrue(pl_dispatch_compute(dispatch, &cp), L"P10g compute dispatch failed");
					}
					pl_tex_destroy(gpu, &lumaTex);

					AdaptiveDownscale::GrainLevelSource gl;
					gl.level = p10gTex;
					gl.blockPx = gs.B;
					gl.codeToEightBit = static_cast<float>(GrainSplit::LevelGpu::CodeToEightBitOf(8));
					gl.sourceCrop = { 0.0f, 0.0f, static_cast<float>(c.w), static_cast<float>(c.h) };
					module.SetGrainLevel(gl);

					pl_tex_params sp{};
					sp.w = c.w; sp.h = c.h; sp.format = srcFmt; sp.sampleable = true; sp.initial_data = rgba.data();
					pl_tex src = pl_tex_create(gpu, &sp);
					Assert::IsNotNull(src);
					auto render = [&](bool advance, std::vector<uint16_t>* pixels) -> double
					{
						pl_tex_params tp{};
						tp.w = c.ow; tp.h = c.oh; tp.format = dstFmt; tp.renderable = true; tp.host_readable = true;
						pl_tex target = pl_tex_create(gpu, &tp);
						pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
						pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
						image.color.transfer = out.color.transfer = pq ? PL_COLOR_TRC_PQ : PL_COLOR_TRC_GAMMA22;
						image.color.primaries = out.color.primaries = pq ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709;
						pl_render_params params = pl_render_default_params;
						params.dither_params = nullptr;
						params.error_diffusion = nullptr;
						params.downscaler = &pl_filter_mitchell;
						params.disable_linear_scaling = c.light != "linear";
						if (advance) ++sequence;
						module.SetFrame(st, sequence, 1.0f / 24.0f);
						const pl_hook* hooks[3] = { module.Measure(), ssim, module.Blend() };
						params.hooks = hooks;
						params.num_hooks = 3;
						const auto t0 = std::chrono::steady_clock::now();
						Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
						pl_gpu_finish(gpu);
						const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
						if (pixels != nullptr)
						{
							pixels->assign(static_cast<size_t>(c.ow) * c.oh * 4, 0);
							pl_tex_transfer_params d{};
							d.tex = target; d.ptr = pixels->data();
							Assert::IsTrue(pl_tex_download(gpu, &d));
						}
						pl_tex_destroy(gpu, &target);
						return ms;
					};
					std::vector<uint16_t> out;
					const double ms = render(true, &out);
					render(false, nullptr);   // the next render polls the stats of the advanced frame
					if (c.light != "linear")
						Assert::IsTrue(module.PublishedGrainUsed(), L"SC-05: live P10g grain level must be used in gamma light");
					const AdaptiveDownscale::Stats stats = module.LastStats();
					// Compute actual per-frame mean grainScale from the live P10g block grid (HybridBlend::GrainBlockTerm).
					const double moduleGrainScale = static_cast<double>(stats.grainScale);
					double frameGrainScale = moduleGrainScale;
					if (p10gTex && p10gTex->params.w > 0 && p10gTex->params.h > 0)
					{
						std::vector<float> p10gHost(static_cast<size_t>(p10gTex->params.w) * p10gTex->params.h * 4u, 0.0f);
						pl_tex_transfer_params dl{};
						dl.tex = p10gTex;
						dl.ptr = p10gHost.data();
						Assert::IsTrue(pl_tex_download(gpu, &dl), L"SC-05: P10g download failed");
						const float eScale = AdaptiveDownscale::GrainLevelEnergyScale(gl.codeToEightBit);
						double sumG = 0.0;
						const size_t nBlk = static_cast<size_t>(p10gTex->params.w) * p10gTex->params.h;
						for (size_t bi = 0; bi < nBlk; ++bi)
							sumG += HybridBlend::GrainBlockTerm(p10gHost[bi * 4u], st.grainLo, st.grainHi, st.grainFloor, eScale);
						frameGrainScale = sumG / static_cast<double>(nBlk);
						++framesRecomputed;
						// fp32 resolution of a mean of terms in [floor, 1] (a few roundings of <= 2^-24 each, averaged): < 1e-6.
						if (frameGrainScale <= st.grainFloor + 1e-6)
							++framesAtFloor;
					}
					// SW-SCALE S04 N2: the module's own value must AGREE with what the test recomputes. The module publishes a
					// scalar marker, not the block mean (AdaptiveDownscale.cpp, Stats: grainScale = grainPublished ? 1 : grain_floor):
					// with the P10g grid handed to it (SetGrainLevel above, every frame) a valid row must say "map in use" (exactly 1,
					// grainFromShared), and only then is the per-block recomputation the grain term the blend applied. A module that
					// ignores the published grid sits at grain_floor (the stuck-at-0.4 mutant) and fails here.
					if (stats.valid)
					{
						if (p10gTex)
							Assert::IsTrue(stats.grainFromShared && moduleGrainScale == 1.0,
								(L"N2: published P10g grid but the module reports grainScale " + std::to_wstring(moduleGrainScale) +
									L" (stuck at grain_floor = the grid was not used)").c_str());
						else
							Assert::IsTrue(moduleGrainScale == static_cast<double>(st.grainFloor) && frameGrainScale == moduleGrainScale,
								L"N2: no P10g grid: the module's grainScale is grain_floor and nothing else is recomputed");
					}
					Assert::IsTrue(std::isfinite(frameGrainScale) && frameGrainScale >= st.grainFloor - 1e-4 && frameGrainScale <= 1.0 + 1e-4,
						L"SC-05: per-frame grainScale must be finite and within [grainFloor, 1.0]");
					minGrainScale = (std::min)(minGrainScale, frameGrainScale);
					maxGrainScale = (std::max)(maxGrainScale, frameGrainScale);
					minFrameLuma = (std::min)(minFrameLuma, frameMeanLuma8);
					maxFrameLuma = (std::max)(maxFrameLuma, frameMeanLuma8);
#ifdef X5AB_TIP_CUT
					if (frameMeanLuma8 > 1.0)
						Assert::IsTrue(stats.meanLuma > 0.0f, L"SC-05: P4 APL meanLuma must be populated on non-black frames");
#endif
					pl_tex_destroy(gpu, &src);
					const uint64_t hash = X5AbSupport::Fnv1a(out.data(), out.size() * sizeof(uint16_t));
					for (int y = 0; y < c.oh; y += 2)
						for (int x = 0; x < c.ow; x += 2)
						{
							const uint16_t* p = &out[(static_cast<size_t>(y) * c.ow + x) * 4];
							const uint16_t y10 = static_cast<uint16_t>(std::lround((0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) / 64.0));
							dump.write(reinterpret_cast<const char*>(&y10), sizeof(y10));
						}
					int cut;
					const char* rule;
					const char* state;
					std::string late = "-";
#ifdef X5AB_TIP_CUT
					cut = tipCut.count(sequence) ? tipCut[sequence] : 0;
					rule = "u7_scene";
					state = tipState.count(sequence) ? tipState[sequence] : "unasked";
					late = tipLate.count(sequence) && tipLate[sequence] ? "1" : "0";
#else
					cut = (prevMean >= 0.0f && std::fabs(stats.meanLuma - prevMean) > 20.0f) ? 1 : 0;
					rule = "meanstep20_derived";
					state = "derived";
#endif
					prevMean = stats.meanLuma;
					char row[320];
					// cut_here / confirmed: filled in when the clip ends (marker @HERE@).
					std::snprintf(row, sizeof(row), "%s,%s,%d,%llu,%d,%.6f,%.6f,%.3f,%d,%s,%s,@HERE@,%s,%016llx,%.3f,%.6f\n", c.name.c_str(),
						side.c_str(), f, static_cast<unsigned long long>(sequence), stats.valid ? 1 : 0, frameGrainScale,
						static_cast<double>(st.wBase) * frameGrainScale,
						stats.meanLuma, cut, rule, state, late.c_str(), static_cast<unsigned long long>(hash), ms, moduleGrainScale);
					rows.push_back(row);
					rowSeqs.push_back(sequence);
				}
				for (size_t i = 0; i < rows.size(); ++i)
				{
					std::string here = "-,-";
#ifdef X5AB_TIP_CUT
					FrameAnalysis::Scene g;
					if (scene.Read(rowSeqs[i], g))
						here = std::string(g.cutHere ? "1" : "0") + "," + (g.confirmed ? "1" : "0");
#endif
					std::string& text = rows[i];
					text.replace(text.find("@HERE@"), 6, here);
					csv << text;
				}
				Assert::IsTrue(rows.size() == static_cast<size_t>(c.frames), L"every requested clip frame must be written");
				// SW-SCALE S04 N2: the old form let a value stuck at any constant below 1 pass (`|| max < 1 - 1e-4`), so a grain
				// term stuck at grain_floor passed. Now (a) a clip whose grid was recomputed must not sit at grain_floor on every
				// frame, and (b) a clip with varying content must move its per-frame grain term by more than its fp32 resolution
				// (< 1e-6, see above; bar 1e-5 = 10x). A clip saturated with grain on every block of every frame can show neither
				// and is not a valid A/B case for the grain term (the failure says so).
				if (framesRecomputed > 0)
					Assert::IsTrue(framesAtFloor < framesRecomputed,
						L"N2: the recomputed grain term sits at grain_floor on every frame (stuck-at-floor, or a clip with no grain variation)");
				if (c.frames >= 2 && (maxFrameLuma - minFrameLuma) > 1.0)
					Assert::IsTrue((maxGrainScale - minGrainScale) > 1e-5,
						L"SC-05 / MEDIUM #13 / N2: live P10g grainScale must respond to real clip content (not stuck at any constant)");
				if (p10gTex)
					pl_tex_destroy(gpu, &p10gTex);
				splitter.Release(gpu);
				module.Release();
			}
			pl_mpv_user_shader_destroy(&ssim);
			pl_dispatch_destroy(&dispatch);
			csv.flush();
			Assert::IsTrue(csv.good(), L"CSV output stream must remain healthy");
		}
	};
