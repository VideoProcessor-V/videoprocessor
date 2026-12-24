// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Included once inside TdHostConnection::ApplyEntrancePicturePass (single TU).

		// ---- Lean GPU Chroma Picture Pass (TdV2ChromaGpuEngine reusing post-gate Luma weights/motionGate/focusMap) ----
		bool chromaApplied = false;
		if (allowChromaByVram)
		{
			// Acquire optional shared kP10cGrainSplitChroma for current chroma plane(s) at chromaStage.
			VpSkeleton::AcquireResult p10cRes0;
			VpSkeleton::AcquireResult p10cRes1;
			const GrainSplit::Gpu::Frame* p10cFrame0 = nullptr;
			const GrainSplit::Gpu::Frame* p10cFrame1 = nullptr;
			if (!perPictureOnly && curMemo.Valid() && seq != 0u && cw > 0 && ch > 0)
			{
				const bool hasRebasedChroma = rebased && effHost != nullptr &&
					(semiPlanarUv
					 ? VpRebase::OwnerFills::HasPublishedRebasedPlane(seq, 1, source.planes[1].texture, cw, ch, effHost)
					 : (VpRebase::OwnerFills::HasPublishedRebasedPlane(seq, cbPlaneIdx, source.planes[cbPlaneIdx].texture, cw, ch, effHost) &&
					    VpRebase::OwnerFills::HasPublishedRebasedPlane(seq, crPlaneIdx, source.planes[crPlaneIdx].texture, cw, ch, effHost)));
				const uint8_t chromaStage = hasRebasedChroma
					? VpRebase::OwnerFills::RebasedStage()
					: uint8_t(0);
				const double rawChromaScale = GrainPreserve::GrainScale(1080.0 * static_cast<double>(ch) / static_cast<double>((std::max)(1, h)));
				const double chromaScale = GrainSplit::Gpu::ScaleRepresentable(rawChromaScale)
					? rawChromaScale
					: (std::max)(0.5, std::floor(rawChromaScale * 8.0 + 0.5) / 8.0);
				const int expectedChromaB = GrainSplit::Gpu::BlockFor(chromaScale);
				GrainSplit::Gpu::ActiveRect chromaGsRect;
				if (!activeAr.Empty() && (activeAr.x0 > 0 || activeAr.y0 > 0 || activeAr.x1 < w || activeAr.y1 < h))
				{
					chromaGsRect.x0 = (activeAr.x0 * cw) / w;
					chromaGsRect.y0 = (activeAr.y0 * ch) / h;
					chromaGsRect.x1 = (std::min)(cw, (activeAr.x1 * cw + w - 1) / w);
					chromaGsRect.y1 = (std::min)(ch, (activeAr.y1 * ch + h - 1) / h);
				}
				const bool floatCb = (source.planes[cbPlaneIdx].texture != nullptr &&
					source.planes[cbPlaneIdx].texture->params.format != nullptr &&
					source.planes[cbPlaneIdx].texture->params.format->type == PL_FMT_FLOAT);
				if (semiPlanarUv)
				{
					const VpSkeleton::VariantKey pairKey = GrainSplit::Gpu::ChromaPairVariantFor(
						cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					VpSkeleton::AcquireResult pairRes = curMemo.memo->Acquire(
						VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, pairKey);
					if (pairRes.Ok() && pairRes.gpu.resource != nullptr)
					{
						const GrainSplit::Gpu::ChromaPairFrame* pair = GrainSplit::Gpu::ChromaPairFrameOf(pairRes);
						const bool floatCompact = (pair != nullptr && floatCb &&
							(pair->cb.storage == GrainSplit::Storage::Compact || pair->cr.storage == GrainSplit::Storage::Compact));
						if (!floatCompact && pair != nullptr &&
							GrainSplit::Gpu::Fits(&pair->cb, cw, ch, expectedChromaB, chromaScale, cuC, swapUv ? 1 : 0, seq, chromaGsRect) &&
							GrainSplit::Gpu::Fits(&pair->cr, cw, ch, expectedChromaB, chromaScale, cuC, swapUv ? 0 : 1, seq, chromaGsRect))
						{
							p10cRes0 = std::move(pairRes);
							p10cFrame0 = &pair->cb;
							p10cFrame1 = &pair->cr;
						}
					}
					if (p10cFrame0 == nullptr || p10cFrame1 == nullptr)
					{
						const VpSkeleton::VariantKey k0 = GrainSplit::Gpu::ChromaVariantFor(
							1, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
						const VpSkeleton::VariantKey k1 = GrainSplit::Gpu::ChromaVariantFor(
							2, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
						p10cRes0 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k0);
						p10cRes1 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k1);
						const GrainSplit::Gpu::Frame* c0 = GrainSplit::Gpu::FrameOf(p10cRes0);
						const GrainSplit::Gpu::Frame* c1 = GrainSplit::Gpu::FrameOf(p10cRes1);
						const bool fc = floatCb && ((c0 && c0->storage == GrainSplit::Storage::Compact) ||
						                            (c1 && c1->storage == GrainSplit::Storage::Compact));
						if (!fc &&
							GrainSplit::Gpu::Fits(c0, cw, ch, expectedChromaB, chromaScale, cuC, swapUv ? 1 : 0, seq, chromaGsRect) &&
							GrainSplit::Gpu::Fits(c1, cw, ch, expectedChromaB, chromaScale, cuC, swapUv ? 0 : 1, seq, chromaGsRect))
						{
							p10cFrame0 = c0;
							p10cFrame1 = c1;
						}
					}
				}
				else if (source.num_planes == 3 && source.planes[cbPlaneIdx].texture != nullptr && source.planes[crPlaneIdx].texture != nullptr)
				{
					int dummyCbBits = cfg.sourceBits;
					int dummyCrBits = cfg.sourceBits;
					double cuCb = 0.0;
					double cuCr = 0.0;
					ResolveTdPlaneCodeDomain(source.planes[cbPlaneIdx].texture, source.repr.bits, dummyCbBits, cuCb);
					ResolveTdPlaneCodeDomain(source.planes[crPlaneIdx].texture, source.repr.bits, dummyCrBits, cuCr);
					const bool floatCr = (source.planes[crPlaneIdx].texture->params.format != nullptr &&
						source.planes[crPlaneIdx].texture->params.format->type == PL_FMT_FLOAT);
					const VpSkeleton::VariantKey k0 = GrainSplit::Gpu::ChromaVariantFor(
						1, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					const VpSkeleton::VariantKey k1 = GrainSplit::Gpu::ChromaVariantFor(
						2, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					p10cRes0 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k0);
					p10cRes1 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k1);
					const GrainSplit::Gpu::Frame* c0 = GrainSplit::Gpu::FrameOf(p10cRes0);
					const GrainSplit::Gpu::Frame* c1 = GrainSplit::Gpu::FrameOf(p10cRes1);
					const bool fc = (floatCb && c0 && c0->storage == GrainSplit::Storage::Compact) ||
					                (floatCr && c1 && c1->storage == GrainSplit::Storage::Compact);
					if (!fc && cuCb > 0.0 && cuCr > 0.0 &&
						GrainSplit::Gpu::Fits(c0, cw, ch, expectedChromaB, chromaScale, cuCb, 0, seq, chromaGsRect) &&
						GrainSplit::Gpu::Fits(c1, cw, ch, expectedChromaB, chromaScale, cuCr, 0, seq, chromaGsRect))
					{
						p10cFrame0 = c0;
						p10cFrame1 = c1;
					}
				}
			}
			const bool haveP10c = (p10cFrame0 != nullptr && p10cFrame1 != nullptr);

			const bool srcCFloat =
				(source.planes[1].texture->params.format != nullptr && source.planes[1].texture->params.format->type == PL_FMT_FLOAT) ||
				(!semiPlanarUv && source.planes[2].texture->params.format != nullptr && source.planes[2].texture->params.format->type == PL_FMT_FLOAT);
			const pl_fmt outFmtC1 = (gpu_->outPlanes[slotIdx][1] != nullptr) ? gpu_->outPlanes[slotIdx][1]->params.format : nullptr;
			const pl_fmt outFmtC2 = (!semiPlanarUv && gpu_->outPlanes[slotIdx][2] != nullptr) ? gpu_->outPlanes[slotIdx][2]->params.format : outFmtC1;
			const bool outCFloat = (outFmtC1 == nullptr || outFmtC1->type == PL_FMT_FLOAT) ||
				(!semiPlanarUv && (outFmtC2 == nullptr || outFmtC2->type == PL_FMT_FLOAT));
			const bool useNative16C = ShouldUseNorm16Bands(cfg) && (fmtRG16 != nullptr) && !srcCFloat && !outCFloat;
			const pl_fmt uvCodeFmt = useNative16C ? fmtRG16 : fmtRG32;
			const double nativeCuC = useNative16C ? ResolveNativeBridgeCodeUnit(cuC, cfg.sourceBits) : 1.0;
			const bool chCleanAffine = useNative16C && haveP10c;
			const double chRecCodeScale = useNative16C ? (1.0 / cuC) : 0.0;
			const double chInCodeScale = useNative16C
				? (haveP10c ? TdV2::Native16BridgeCodeScale(cfg.sourceBits) : (1.0 / cuC))
				: 1.0;

			pl_tex curUvCodeTex = nullptr;
			pl_tex cleanUvCodeTex = nullptr;
			pl_tex codedDeltaTex = nullptr;
			if (Gpu::Detail::EnsureTex(gpu, gpu_->curUvCodeTex, cw, ch, uvCodeFmt, true, true, false, false) &&
				(!haveP10c || Gpu::Detail::EnsureTex(gpu, gpu_->cleanUvCodeTex, cw, ch, uvCodeFmt, true, true, false, false)) &&
				Gpu::Detail::EnsureTex(gpu, gpu_->codedDeltaTex, cw, ch, fmtRG32, true, true, false, false))
			{
				curUvCodeTex = gpu_->curUvCodeTex;
				cleanUvCodeTex = haveP10c ? gpu_->cleanUvCodeTex : nullptr;
				codedDeltaTex = gpu_->codedDeltaTex;
			}

			if (curUvCodeTex != nullptr && codedDeltaTex != nullptr)
			{
				const std::string baseChHdr = VpvGpu::DefineInt("TD_BR_CW", cw) + VpvGpu::DefineInt("TD_BR_CH", ch) +
					VpvGpu::DefineInt("TD_BR_SEMIPLANAR", semiPlanarUv ? 1 : 0);
				std::string upChHdr = baseChHdr + (useNative16C ? VpvGpu::DefineInt("TD_BR_UV_RAW_UNORM", 1) : std::string());
				float uCuCF = static_cast<float>(cuC);
				float uStoreScaleCF = static_cast<float>(nativeCuC);
				float uRecCodeScaleCF = static_cast<float>(useNative16C ? chRecCodeScale : 1.0);
				float uRecNormScaleCF = static_cast<float>(useNative16C ? 1.0 : cuC);
				float uSwapF = swapUv ? 1.0f : 0.0f;
				float uSwapP10cF = 0.0f; // GrainSplitVariantOwner already emits logical (Cb, Cr).
				pl_shader_var repVars[4] = {
					VpvGpu::Var("u_code_unit_c", &uCuCF),
					VpvGpu::Var("u_swap_uv", &uSwapF),
					VpvGpu::Var("u_rec_code_scale_c", &uRecCodeScaleCF),
					VpvGpu::Var("u_rec_norm_scale_c", &uRecNormScaleCF)
				};
				pl_shader_var upVars[4] = {
					VpvGpu::Var("u_code_unit_c", &uCuCF),
					VpvGpu::Var("u_swap_uv", &uSwapF),
					VpvGpu::Var("u_store_scale_c", &uStoreScaleCF),
					VpvGpu::Var("u_swap_uv_p10c", &uSwapP10cF)
				};
				std::vector<pl_shader_desc> upDescs;
				if (semiPlanarUv)
				{
					upDescs.push_back(VpvGpu::Sampled("src_uv", source.planes[1].texture));
				}
				else
				{
					upDescs.push_back(VpvGpu::Sampled("src_cb", source.planes[cbPlaneIdx].texture));
					upDescs.push_back(VpvGpu::Sampled("src_cr", source.planes[crPlaneIdx].texture));
				}
				upDescs.push_back(VpvGpu::Storage("out_uv_codes", curUvCodeTex));
				if (cleanUvCodeTex != nullptr)
				{
					upChHdr += VpvGpu::DefineInt("TD_BR_HAS_P10C", 1);
					upChHdr += GrainSplit::Gpu::ViewGlsl(p10cFrame0->storage, p10cFrame0->codeUnit);
					upChHdr += GrainSplit::Gpu::ViewGlslCr(p10cFrame1->storage, p10cFrame1->codeUnit);
					GrainSplit::Gpu::BindView(*p10cFrame0, upDescs);
					GrainSplit::Gpu::BindViewCr(*p10cFrame1, upDescs);
					upDescs.push_back(VpvGpu::Storage("out_clean_uv_codes", cleanUvCodeTex));
				}
				const bool unpackedUv = VpvGpu::PassWithParamSsboOverflow(
					gpu, dispatch, gpu_->bridgeSsboPool,
					semiPlanarUv ? "td_stage4_unpack_uv_semi" : "td_stage4_unpack_uv_planar",
					upChHdr, kShaderUnpackChromaCodesBody,
					upDescs.data(), static_cast<int>(upDescs.size()), upVars, cleanUvCodeTex != nullptr ? 4 : 3,
					Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);

				if (unpackedUv)
				{
					++totalDispatches;
					pl_tex prevUvTex = nullptr;
					uint64_t prevUvSeq = 0;
					pl_tex nextUvTex = nullptr;
					uint64_t nextUvSeq = 0;
					const bool allowFwdUv = !horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0;
					if (!perPictureOnly)
					{
						for (const LiveGpuRuntime::ChromaHistSlot& chs : gpu_->chromaHist)
						{
							const bool compat = chs.valid && chs.cw == cw && chs.ch == ch &&
								chs.sourceBits == cfg.sourceBits && chs.isNorm16 == useNative16C &&
								chs.isAffine == chCleanAffine && chs.lumaActive == effActiveAr &&
								std::fabs(chs.codeScale - chInCodeScale) <= 1e-4 && chs.uvTex != nullptr;
							if (!compat)
								continue;
							if (prevUvTex == nullptr && chs.seq + 1u == seq)
							{
								prevUvTex = chs.uvTex;
								prevUvSeq = chs.seq;
							}
							else if (allowFwdUv && nextUvTex == nullptr && chs.seq == seq + 1u)
							{
								nextUvTex = chs.uvTex;
								nextUvSeq = chs.seq;
							}
						}
					}

					const int freshLumaK = (go.lumaActiveRefCount > 0)
						? go.lumaActiveRefCount
						: ((go.activeRefCount > 0u) ? gpu_->lumaEngine.LastLumaActiveRefCount() : 0);
					const bool hasFreshLumaExports = (freshLumaK > 0);
					RefRole lumaRoles[3] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::Carry };
					if (hasFreshLumaExports)
					{
						for (int ri = 0; ri < 3; ++ri)
						{
							const int lr = (go.lumaActiveRefCount > 0)
								? go.lumaRefRoles[ri]
								: gpu_->lumaEngine.LastLumaRefRole(ri);
							if (lr >= 0 && lr <= static_cast<int>(RefRole::Carry))
								lumaRoles[ri] = static_cast<RefRole>(lr);
						}
					}

					Gpu::ChromaGpuInput ci{};
					ci.seq = gi.seq;
					ci.lumaW = w;
					ci.lumaH = h;
					ci.deliveredFormat = delivFmt;
					ci.codedSubsampling = codedSub;
					ci.gridStatus = ChromaGridStatus::Identified;
					// PROD-19: Unambiguous chroma siting priority:
					//   1. Yuv444 -> Center (0.0, 0.0)
					//   2. Explicit non-zero plane shifts (> 1e-4f) -> signaled shifts (clamping Yuv422 vertical offset to 0.0)
					//   3. Explicit PL_CHROMA_CENTER (or PL_CHROMA_UNKNOWN with HasSourceRingCenterChroma / rebased finite {0,0}) -> Center
					//   4. Explicit PL_CHROMA_LEFT -> Left (-0.5, 0.0); PL_CHROMA_TOP_LEFT -> TopLeftType2 (-0.5, -0.5 on 4:2:0, -0.5, 0.0 on 4:2:2)
					//   5. PL_CHROMA_UNKNOWN fallback -> BT.2020/2100 TopLeftType2 (4:2:0) else Left (4:2:2 vertical offset 0.0).
					{
						if (codedSub == ChromaSubsampling::Yuv444)
						{
							ci.siting = SitingSpec::Center();
						}
						else
						{
							const float sx = source.planes[cbPlaneIdx].shift_x;
							const float sy = source.planes[cbPlaneIdx].shift_y;
							const bool finiteSiting = std::isfinite(sx) && std::isfinite(sy);
							const bool nonZeroSiting = finiteSiting && (std::fabs(sx) > 1e-4f || std::fabs(sy) > 1e-4f);
							SitingSpec s{};
							if (nonZeroSiting)
							{
								s.shiftX = (cw < w) ? (std::max)(-4.0f, (std::min)(4.0f, sx)) : 0.0f;
								s.shiftY = (ch < h) ? (std::max)(-4.0f, (std::min)(4.0f, sy)) : 0.0f;
							}
							else
							{
								pl_chroma_location loc = ReprChromaLocation(source.repr);
								if (loc == PL_CHROMA_UNKNOWN && HasSourceRingCenterChroma(effHost, seq, curMemo))
									loc = PL_CHROMA_CENTER;
								else if (loc == PL_CHROMA_UNKNOWN)
									loc = QuerySourceRingChromaLocation(effHost, seq, curMemo);
								if (loc == PL_CHROMA_CENTER || (loc == PL_CHROMA_UNKNOWN && rebased && finiteSiting))
								{
									s = SitingSpec::Center();
								}
								else if (loc == PL_CHROMA_LEFT)
								{
									s = SitingSpec::Left();
								}
								else if (loc == PL_CHROMA_TOP_LEFT)
								{
									s = (ch < h) ? SitingSpec::TopLeftType2() : SitingSpec::Left();
								}
								else if (loc == PL_CHROMA_TOP_CENTER)
								{
									s = { 0.0f, (ch < h) ? -0.5f : 0.0f };
								}
								else if (loc == PL_CHROMA_BOTTOM_LEFT)
								{
									s = { -0.5f, (ch < h) ? 0.5f : 0.0f };
								}
								else if (loc == PL_CHROMA_BOTTOM_CENTER)
								{
									s = { 0.0f, (ch < h) ? 0.5f : 0.0f };
								}
								else
								{
									const bool isBt2020 =
										(source.repr.sys == PL_COLOR_SYSTEM_BT_2020_NC ||
										 source.repr.sys == PL_COLOR_SYSTEM_BT_2020_C ||
										 source.repr.sys == PL_COLOR_SYSTEM_BT_2100_PQ ||
										 source.repr.sys == PL_COLOR_SYSTEM_BT_2100_HLG ||
										 source.color.primaries == PL_COLOR_PRIM_BT_2020);
									s = (isBt2020 && ch < h) ? SitingSpec::TopLeftType2() : SitingSpec::Left();
								}
								if (cw >= w) s.shiftX = 0.0f;
								if (ch >= h) s.shiftY = 0.0f;
							}
							ci.siting = s;
						}
					}
					ci.matrix = MatrixSpecForColorSpace(source.repr, source.color);
					ci.activeRect = activeAr;
					ci.receivedTex = curUvCodeTex;
					ci.cleanUvTex = cleanUvCodeTex;
					ci.hasCleanSplit = (cleanUvCodeTex != nullptr);
					ci.inputCodeScale = chInCodeScale;
					ci.inputCodeAffine = chCleanAffine;
					ci.receivedInputCodeScale = chRecCodeScale;
					ci.prevPeak.cleanUvTex = prevUvTex;
					if (prevUvTex != nullptr)
						ci.prevPeak.SetCleanSeq(prevUvSeq);
					ci.prevPeak.isExactCopyOfCurrent = gi.prevPeak.isExactCopyOfCurrent;
					if (prevCamH.valid)
					{
						ci.prevPeak.cameraHomography = prevCamH;
						ci.prevPeak.hasCameraHomography = true;
					}
					ci.nextPeak.cleanUvTex = nextUvTex;
					if (nextUvTex != nullptr)
						ci.nextPeak.SetCleanSeq(nextUvSeq);
					if (nextCamH.valid)
					{
						ci.nextPeak.cameraHomography = nextCamH;
						ci.nextPeak.hasCameraHomography = true;
					}
					if (isMainFrameA)
					{
						const bool chromaCamChanged =
							(lastChromaPrevCamValid_ != prevCamH.valid) ||
							(lastChromaNextCamValid_ != nextCamH.valid);
						lastChromaPrevCamValid_ = prevCamH.valid;
						lastChromaNextCamValid_ = nextCamH.valid;
						if (chromaCamChanged)
							RebuildStatusString();
					}
					ci.motionVecTex = gpu_->motionVecAtlasTex;
					ci.motionMetaTex = gpu_->motionMetaAtlasTex;
					ci.motionMetaFbSlotMask = fbSlotMask;
					ci.explicitFocusChangeCells = targetMasks.focusChangePtr;
					ci.p11FocusConfidence = targetMasks.inFocusConfPtr;
					ci.faceMask = targetMasks.facePtr;
					ci.fastObjectMaskTex = sharedFoMaskTex;
					ci.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : targetMasks.fastObjPtr;
					ci.hasStepPrior = gi.hasStepPrior;
					ci.estimatedStepDelta = gi.estimatedStepDelta;
					ci.transformIdentified8x8 = gi.transformIdentified8x8;
					ci.isCutOrSpanInvalid = isCut;
					ci.isFlash = isFlash;
					ci.fadeKeep = fadeKeep;
					ci.isPulldownRepeat = gi.isPulldownRepeat;
					ci.isAnchorFrame = gi.isConfirmedPeak;
					if (hasMultiHopCarryH)
					{
						ci.anchorCameraHomography = carryCamH;
						ci.hasAnchorMotion = true;
						ci.anchorFrameSpan = carrySpan;
					}
					ci.lumaCellWeightsTex = hasFreshLumaExports
						? ((go.lumaCellWeightsTex != nullptr) ? go.lumaCellWeightsTex : gpu_->lumaEngine.LastLumaCellWeightsTex())
						: nullptr;
					ci.lumaCellDiagCTex = hasFreshLumaExports
						? ((go.lumaCellDiagCTex != nullptr) ? go.lumaCellDiagCTex : gpu_->lumaEngine.LastLumaCellDiagCTex())
						: nullptr;
					ci.lumaMotionGateTex = hasFreshLumaExports
						? ((go.lumaMotionGateTex != nullptr) ? go.lumaMotionGateTex : gpu_->lumaEngine.LastLumaMotionGateTex())
						: nullptr;
					ci.lumaFocusMapTex = hasFreshLumaExports
						? ((go.lumaFocusMapTex != nullptr) ? go.lumaFocusMapTex : gpu_->lumaEngine.LastLumaFocusMapTex())
						: nullptr;
					ci.lumaRefRoles = hasFreshLumaExports ? lumaRoles : nullptr;
					ci.lumaActiveRefCount = freshLumaK;
					ci.frameRole = gi.frameRole;

					// F2: Skip outDelivUvTex & td_v2_chroma_apply_yuv on identity grid; repack applies codedDeltaTex inline!
					Gpu::ChromaGpuOutput co{};
					co.outCodedDeltaTex = codedDeltaTex;
					co.outDeliveredUvTex = nullptr;

					const bool chromaOk = gpu_->chromaEngine.ProcessChromaGpu(gpu, dispatch, ci, co, &gpu_->arena, passStandIns);
					if (syncFallback)
						syncFallback(gpu_->arena.FrameDecision());
					if (chromaOk && co.succeeded)
					{
						totalDispatches += co.dispatchCount;
						bool repackedUv = false;
						if (semiPlanarUv)
						{
							pl_shader_desc rpDescs[3] = {
								VpvGpu::Sampled("in_uv_codes", curUvCodeTex),
								VpvGpu::Sampled("in_coded_delta", codedDeltaTex),
								VpvGpu::Storage("out_plane_uv", gpu_->outPlanes[slotIdx][1])
							};
							repackedUv = VpvGpu::PassWithParamSsboOverflow(
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_uv_semi", baseChHdr, kShaderRepackChromaPlanesBody,
								rpDescs, 3, repVars, 4, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
						}
						else
						{
							pl_shader_desc rpDescs[4] = {
								VpvGpu::Sampled("in_uv_codes", curUvCodeTex),
								VpvGpu::Sampled("in_coded_delta", codedDeltaTex),
								VpvGpu::Storage("out_plane_cb", gpu_->outPlanes[slotIdx][cbPlaneIdx]),
								VpvGpu::Storage("out_plane_cr", gpu_->outPlanes[slotIdx][crPlaneIdx])
							};
							repackedUv = VpvGpu::PassWithParamSsboOverflow(
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_uv_planar", baseChHdr, kShaderRepackChromaPlanesBody,
								rpDescs, 4, repVars, 4, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
						}
						if (repackedUv)
						{
							++totalDispatches;
							for (int p = 1; p < source.num_planes; ++p)
								result.planes[p].texture = gpu_->outPlanes[slotIdx][p];
							chromaApplied = true;
							if (gpu_->chromaFallbackEngaged)
							{
								gpu_->chromaFallbackEngaged = false;
								gpu_->chromaFallbackReason.clear();
								passStandIns->Clear(StandInKind::GpuDispatchFailed);
								SyncProductFallback(syncFallback);
							}
						}
						else
						{
							gpu_->chromaFallbackEngaged = true;
							gpu_->chromaFallbackReason = "Temporal detail GPU chroma repack failed";
							passStandIns->Engage(StandInKind::GpuDispatchFailed, "TdHostConnection chroma UV repack dispatch failed (Rule 4 visible)");
							SyncProductFallback(syncFallback);
						}
					}
					else
					{
						gpu_->chromaFallbackEngaged = true;
						gpu_->chromaFallbackReason = "Temporal detail GPU chroma pass failed (" + co.lastError + ")";
						passStandIns->Engage(StandInKind::GpuDispatchFailed, "TdHostConnection ProcessChromaGpu failed (Rule 4 visible)");
						SyncProductFallback(syncFallback);
					}

					// F2 O(1) UV Ring Pointer Swap (eliminates td_stage4_copy_hist_uv dispatch & DRAM copy!).
					if (!perPictureOnly && !effectiveCadenceRepeat && !isFlash && !isCut)
					{
						LiveGpuRuntime::ChromaHistSlot& dstHist = gpu_->chromaHist[static_cast<size_t>(gpu_->chromaHistWrite)];
						pl_tex& srcHistRef = (cleanUvCodeTex != nullptr) ? gpu_->cleanUvCodeTex : gpu_->curUvCodeTex;
						std::swap(dstHist.uvTex, srcHistRef);
						dstHist.valid = (dstHist.uvTex != nullptr);
						dstHist.seq = seq;
						dstHist.cw = cw;
						dstHist.ch = ch;
						dstHist.sourceBits = cfg.sourceBits;
						dstHist.isNorm16 = useNative16C;
						dstHist.isAffine = chCleanAffine;
						dstHist.codeScale = chInCodeScale;
						dstHist.lumaActive = effActiveAr;
						gpu_->chromaHistWrite = 1 - gpu_->chromaHistWrite;
					}
				}
			}
		}

		// Update VramUsers heldBytes after persistent allocations settle.
		const VpSkeleton::VramUser vUser = LiveGpuRuntime::MakeHostVramUser(
			w, h, cw, ch, delivFmt, codedSub, cfg, nullptr, nullptr, nullptr,
			curYIsFloat, curCIsFloat, gpu_->lastYOutBpp, gpu_->lastCOutBpp);
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserTemporalDetail, true);
		VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		gpu_->vramDeclared = true;

		if (!perPictureOnly && !effectiveCadenceRepeat && slotIdx == 0)
		{
			lastMainHistorySeq_ = seq;
			hasMainHistorySeq_ = true;
			lastMainOutPlanes_ = chromaApplied ? source.num_planes : 1;
		}

		// SEAM-25: Publish updated live engine product snapshot for downstream consumers (ReadToday).
		if (slotIdx == 0)
		{
			LiveTdProductInputs pubIn = lastProductInputs_;
			pubIn.settings = lastRuntimeSettings_;
			pubIn.originalPathway = false;
			pubIn.wiredToLiveRenderer = true;
			pubIn.picturePassConnected = true;
			const int pubLumaK = (go.lumaActiveRefCount > 0)
				? go.lumaActiveRefCount
				: ((go.activeRefCount > 0u) ? gpu_->lumaEngine.LastLumaActiveRefCount() : 0);
			const bool pubHasFreshLumaExports = (pubLumaK > 0);
			pubIn.mapsValid = pubHasFreshLumaExports &&
				(go.lumaCellWeightsTex != nullptr || gpu_->lumaEngine.LastLumaCellWeightsTex() != nullptr);
			pubIn.deltaValid = true;
			pubIn.blocksValid = true;
			pubIn.memoryValid = gpu_->lumaEngine.HasCarry();
			pubIn.anchorPassValid = gi.isConfirmedPeak;
			pubIn.anchorRefsValid = hasMultiHopCarryH || (go.activeRefCount > 0u);
			pubIn.trailValid = (go.activeRefCount > 0u) || pubHasFreshLumaExports;
			pubIn.refinedFieldValid = hasPrevMotion || hasNextMotion || prevCamH.valid || nextCamH.valid;
			lastProductInputs_ = pubIn;
			snapshot_ = BuildLiveTdProductSnapshot(pubIn);
			if (snapshot_.engineRequested)
				PublishHostLiveSnapshot(snapshot_.snapshot);
		}

		gpu_->lastDispatches = static_cast<uint64_t>(totalDispatches);
		gpu_->lastBandRingHits = go.bandRingHits;
		gpu_->lastBandRingMisses = go.bandRingMisses;
		gpu_->lastActiveRefs = go.activeRefCount;
		gpu_->lastLateCarryApplied = false;

		char sumBuf[576] = {};
		std::string sliceInfo;
		if (go.bandRingMisses > 0u || (nextDiag != nullptr && std::strcmp(nextDiag, "code-ring") != 0 && std::strcmp(nextDiag, "disabled") != 0))
		{
			sliceInfo = ", slice=" + (gpu_->lastSliceDiag.empty() ? std::string("none") : gpu_->lastSliceDiag);
			if (gpu_->registeredSpare != nullptr)
			{
				const VpSkeleton::SpareReport& sr = gpu_->registeredSpare->LastReport();
				sliceInfo += "/spare=" + std::string(VpSkeleton::SpareOutcomeName(sr.outcome));
				if (sr.sliceSkipped > 0u)
					sliceInfo += "(sk=" + std::to_string(sr.sliceSkipped) + ")";
			}
		}
		const bool missingExpectedMotion = !perPictureOnly && seq >= 1u &&
			(!hasPrevMotion || (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0 && !hasNextMotion));
		if (p10Frame == nullptr || nextCleanTex == nullptr || missingExpectedMotion)
		{
			if (missingExpectedMotion)
			{
				const char* pWhy = (prevMotWhy != nullptr && prevMotWhy[0] != '\0') ? prevMotWhy : "-";
				const char* nWhy = (nextMotWhy != nullptr && nextMotWhy[0] != '\0') ? nextMotWhy : "-";
				std::snprintf(sumBuf, sizeof(sumBuf),
					"%s, refs=%zu, chroma=%s, carry=%s, bandRing=%llu/%llu, p10=%s, next=%s, mot=%d/%d, motSrc=%s/%s, motWhy=%s/%s%s",
					HorizonShortTag(horizonDecision_.level),
					go.activeRefCount,
					chromaApplied ? "active" : (hasChromaPlanes ? (gpu_->chromaFallbackEngaged ? "failed" : "shed") : "luma-only"),
					gpu_->lumaEngine.HasCarry() ? "warm" : "cold",
					static_cast<unsigned long long>(go.bandRingHits),
					static_cast<unsigned long long>(go.bandRingMisses),
					p10Diag,
					nextDiag,
					hasPrevMotion ? 1 : 0,
					hasNextMotion ? 1 : 0,
					prevMotSrc,
					nextMotSrc,
					pWhy,
					nWhy,
					sliceInfo.c_str());
			}
			else
			{
				std::snprintf(sumBuf, sizeof(sumBuf),
					"%s, refs=%zu, chroma=%s, carry=%s, bandRing=%llu/%llu, p10=%s, next=%s, mot=%d/%d, motSrc=%s/%s%s",
					HorizonShortTag(horizonDecision_.level),
					go.activeRefCount,
					chromaApplied ? "active" : (hasChromaPlanes ? (gpu_->chromaFallbackEngaged ? "failed" : "shed") : "luma-only"),
					gpu_->lumaEngine.HasCarry() ? "warm" : "cold",
					static_cast<unsigned long long>(go.bandRingHits),
					static_cast<unsigned long long>(go.bandRingMisses),
					p10Diag,
					nextDiag,
					hasPrevMotion ? 1 : 0,
					hasNextMotion ? 1 : 0,
					prevMotSrc,
					nextMotSrc,
					sliceInfo.c_str());
			}
		}
		else
		{
			std::snprintf(sumBuf, sizeof(sumBuf), "%s, refs=%zu, chroma=%s, carry=%s, bandRing=%llu/%llu, motSrc=%s/%s%s",
				HorizonShortTag(horizonDecision_.level),
				go.activeRefCount,
				chromaApplied ? "active" : (hasChromaPlanes ? (gpu_->chromaFallbackEngaged ? "failed" : "shed") : "luma-only"),
				gpu_->lumaEngine.HasCarry() ? "warm" : "cold",
				static_cast<unsigned long long>(go.bandRingHits),
				static_cast<unsigned long long>(go.bandRingMisses),
				prevMotSrc,
				nextMotSrc,
				sliceInfo.c_str());
		}
		if (slotIdx == 0)
		{
			livePictureSummary_ = sumBuf;
			RebuildStatusString();
		}
		return true;
