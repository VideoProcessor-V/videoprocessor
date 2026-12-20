// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// VP-V tests split out of Bill's MotionRendererTests.cpp by tools/m2/move_tests.py.
#include "pch.h"
#include "CppUnitTest.h"
#include <vprenderer/TemporalRenderer.h>
#include <vprenderer/NativeStatsOverlayPlacement.h>
#include <vprenderer/DisplayFrameCache.h>
#include <vprenderer/DisplayVsyncClock.h>
#include <vprenderer/InputAnalysisCadence.h>
#include <vprenderer/SourceUploadBatch.h>
#include <vprenderer/PresentationAnalysisBudget.h>
#include <vprenderer/AnalysisPerformanceWindow.h>
#include <vprenderer/OptionalAnalysisWorker.h>
#include <vprenderer/AlphaPresentationTelemetry.h>
#include <future>
#include <vprenderer/NlsPipelinePreparation.h>
#include <vprenderer/SubtitlePipelinePreparation.h>
#include <vprenderer/TemporalPresentationLedger.h>
#include <SubtitleCutPasteShader.h>
#include <vprenderer/LibplaceboRenderParameters.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/utils/upload.h>
#include <array>
#include <fstream>
#include <cstdint>
#include <type_traits>
#include "RendererProfileConfig.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <vector>
using namespace Microsoft::VisualStudio::CppUnitTestFramework;
namespace {
struct GpuFixture {
    pl_d3d11 device=nullptr;
    SubtitlePreparationRenderer preparation;
    pl_renderer renderer=nullptr;pl_tex source=nullptr,target=nullptr,clean=nullptr,layer=nullptr,luma=nullptr,chroma=nullptr;
    pl_frame input{},output{},cleanInput{},p010Input{};TemporalRenderer temporal;
    GpuFixture()=default;
    bool Create(const char* testName){
        std::string devName;
        pl_d3d11_params d=ExtendedRangeGpuProbe::TestDeviceParams(&devName);device=pl_d3d11_create(nullptr,&d);
        if(!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,testName,
            device!=nullptr,"D3D11 fixture unavailable"))
            return false;
        renderer=pl_renderer_create(nullptr,device->gpu);
        Assert::IsTrue(renderer!=nullptr,L"libplacebo renderer creation failed");
        pl_tex_params params{};params.w=64;params.h=64;
        params.format=pl_find_named_fmt(device->gpu,"rgba8");
        Assert::IsTrue(params.format!=nullptr,L"RGBA8 missing");
        params.sampleable=true;params.renderable=true;params.blit_src=true;params.blit_dst=true;
        params.host_writable=true;params.host_readable=true;
        source=pl_tex_create(device->gpu,&params);target=pl_tex_create(device->gpu,&params);
        const pl_fmt half=pl_find_named_fmt(device->gpu,"rgba16f");
        Assert::IsTrue(half!=nullptr,L"RGBA16F missing");params.format=half;
        clean=pl_tex_create(device->gpu,&params);layer=pl_tex_create(device->gpu,&params);
        Assert::IsTrue(clean&&layer,L"Composition texture allocation failed");
        Assert::IsTrue(source&&target,L"Texture allocation failed");
        input.num_planes=1;input.planes[0].texture=source;input.planes[0].components=4;
        for(int c=0;c<4;++c)input.planes[0].component_mapping[c]=c;
        input.repr=pl_color_repr_rgb;input.color=pl_color_space_srgb;input.crop={0,0,64,64};
        output=input;output.planes[0].texture=target;
        cleanInput=input;cleanInput.planes[0].texture=clean;cleanInput.repr.sys=PL_COLOR_SYSTEM_RGB;
        cleanInput.repr.levels=PL_COLOR_LEVELS_FULL;cleanInput.repr.alpha=PL_ALPHA_NONE;
        return true;
    }
    ~GpuFixture(){temporal.Clear();preparation.Reset();if(device){pl_tex_destroy(device->gpu,&source);pl_tex_destroy(device->gpu,&target);pl_tex_destroy(device->gpu,&clean);pl_tex_destroy(device->gpu,&layer);pl_tex_destroy(device->gpu,&luma);pl_tex_destroy(device->gpu,&chroma);pl_renderer_destroy(&renderer);pl_d3d11_destroy(&device);}}
    void Upload(int gray,bool fields=false){
        std::vector<unsigned char> pixels(64*64*4,255);
        for(int y=0;y<64;++y)for(int x=0;x<64;++x){const size_t o=(y*64+x)*4;
            pixels[o]=fields?(y%2?0:255):static_cast<unsigned char>(gray);
            pixels[o+1]=fields?0:static_cast<unsigned char>(gray);
            pixels[o+2]=fields?(y%2?255:0):static_cast<unsigned char>(gray);
        }
        pl_tex_transfer_params upload{};upload.tex=source;upload.ptr=pixels.data();
        Assert::IsTrue(pl_tex_upload(device->gpu,&upload));
    }
};
}
TEST_CLASS(MotionRendererTestsVpv){public:

                            
    // Hunt 2 (08 #1): a deinterlaced frame is drawn from the retained copy; with
    // Extended Range the current frame's colour is relabelled after Capture, so
    // the copy must carry that label (else the ER hooks and libplacebo both convert).
    BEGIN_TEST_METHOD_ATTRIBUTE(HistoryFramesTakeThePreparedColourWhenGiven)
        TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
    END_TEST_METHOD_ATTRIBUTE()
    TEST_METHOD(HistoryFramesTakeThePreparedColourWhenGiven){
        GpuFixture g;if(!g.Create("HistoryFramesTakeThePreparedColourWhenGiven"))return;
        MotionConfig::Settings settings;
        settings.deinterlace="force";settings.algorithm="bob";settings.cadence="frame";
        for(uint64_t i=0;i<3;++i){
            g.Upload(128);
            g.temporal.Begin(settings,30,60,false,1,1,i+1,double(i)/30,false);
            Assert::IsTrue(g.temporal.Capture(g.device->gpu,g.input,i+1));
        }
        Assert::IsTrue(g.temporal.Active()&&!g.temporal.Mixing());
        auto params=pl_render_default_params;
        params.dither_params=nullptr;params.deband_params=nullptr;params.peak_detect_params=nullptr;
        auto read=[&]{
            std::vector<unsigned char> pixels(64*64*4);
            pl_tex_transfer_params r{};r.tex=g.target;r.ptr=pixels.data();
            Assert::IsTrue(pl_tex_download(g.device->gpu,&r));
            const size_t o=(32*64+32)*4;
            return std::array<int,3>{pixels[o],pixels[o+1],pixels[o+2]};
        };
        pl_frame relabelled=g.input;
        relabelled.color.transfer=PL_COLOR_TRC_LINEAR;
        pl_frame alt=g.input;
        alt.color.transfer=PL_COLOR_TRC_GAMMA28;
        Assert::IsTrue(pl_render_image(g.renderer,&relabelled,&g.output,&params));
        const auto directLinear=read();
        Assert::IsTrue(pl_render_image(g.renderer,&alt,&g.output,&params));
        const auto directGamma28=read();
        g.temporal.outputPts=1./30;
        // Same prepared colour override across repeated renders reuses history consistently.
        Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(g.temporal,g.renderer,relabelled,g.output,params,0,&relabelled.color));
        const auto firstOverride=read();
        Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(g.temporal,g.renderer,relabelled,g.output,params,0,&relabelled.color));
        const auto reusedOverride=read();
        // Changing the override invalidates/re-applies the colour label to the retained history.
        Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(g.temporal,g.renderer,alt,g.output,params,0,&alt.color));
        const auto changedOverride=read();
        // Rendering without an override falls back to the captured sRGB label (distinct by >= 20 codes).
        Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(g.temporal,g.renderer,relabelled,g.output,params,0,nullptr));
        const auto noOverride=read();
        for(int c=0;c<3;++c){
            Assert::IsTrue(std::abs(firstOverride[c]-directLinear[c])<=1,L"prepared colour override not applied to history");
            Assert::AreEqual(firstOverride[c],reusedOverride[c],L"identical prepared colour override must remain consistent");
            Assert::IsTrue(std::abs(changedOverride[c]-directGamma28[c])<=1,L"changing prepared colour override must take effect");
            Assert::IsTrue(std::abs(changedOverride[c]-firstOverride[c])>=20,L"override change must visibly alter output");
            Assert::IsTrue(std::abs(noOverride[c]-directLinear[c])>=20,L"nullptr override must stay distinguishable from prepared colour");
        }
    }
    // Hunt 2 (08 #1) with the real Extended Range hooks: gamma 2.4 source on a
    // gamma 2.2 output (the carry re-encodes). Deinterlaced through the temporal
    // renderer with the prepared colour = the direct single-frame render with the
    // same hooks; with the captured label the gamma is converted twice.
    BEGIN_TEST_METHOD_ATTRIBUTE(DeinterlacedExtendedRangeConvertsEachFrameOnce)
        TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
    END_TEST_METHOD_ATTRIBUTE()
    TEST_METHOD(DeinterlacedExtendedRangeConvertsEachFrameOnce){
        GpuFixture g;if(!g.Create("DeinterlacedExtendedRangeConvertsEachFrameOnce"))return;MotionConfig::Settings settings;settings.deinterlace="force";settings.algorithm="bob";settings.cadence="frame";
        pl_color_space source{};source.primaries=PL_COLOR_PRIM_BT_709;source.transfer=PL_COLOR_TRC_GAMMA24;
        pl_color_space output=source;output.transfer=PL_COLOR_TRC_GAMMA22;
        g.input.color=source;g.output.color=output;
        for(uint64_t i=0;i<3;++i){g.Upload(128);g.temporal.Begin(settings,30,60,false,1,1,i+1,double(i)/30,false);Assert::IsTrue(g.temporal.Capture(g.device->gpu,g.input,i+1));}
        const ExtendedRange::Decision decision=ExtendedRange::Decide(true,ExtendedRange::Settings{},source,output,nullptr,PL_LUT_UNKNOWN);
        Assert::IsTrue(decision.Active()&&decision.convertGamma);
        ExtendedRange::Hooks hooks;struct HooksDestroyGuard{ExtendedRange::Hooks& h;~HooksDestroyGuard(){h.Release();}} hooksGuard{hooks};std::vector<const pl_hook*> list;pl_frame prepared=g.input;
        ExtendedRange::Prepare(ExtendedRange::ForTemporal(decision,g.temporal.Mixing()),hooks,prepared.color,output,list,true);
        Assert::IsTrue(pl_color_space_equal(&prepared.color,&output));
        auto params=pl_render_default_params;params.dither_params=nullptr;params.deband_params=nullptr;params.peak_detect_params=nullptr;
        params.hooks=list.data();params.num_hooks=static_cast<int>(list.size());
        auto read=[&]{std::vector<unsigned char> pixels(64*64*4);pl_tex_transfer_params r{};r.tex=g.target;r.ptr=pixels.data();
            Assert::IsTrue(pl_tex_download(g.device->gpu,&r));const size_t o=(32*64+32)*4;return std::array<int,3>{pixels[o],pixels[o+1],pixels[o+2]};};
        Assert::IsTrue(pl_render_image(g.renderer,&prepared,&g.output,&params));const auto direct=read();
        g.temporal.outputPts=1./30;
        Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(g.temporal,g.renderer,prepared,g.output,params,0,&prepared.color));
        const auto once=read();
        Assert::IsTrue(g.temporal.Render(g.renderer,prepared,g.output,params));const auto twice=read();
        const auto errors=pl_renderer_get_errors(g.renderer);
        hooks.Release();
        Assert::AreEqual(0,errors.num_disabled_hooks,L"libplacebo disabled an Extended Range hook");
        // 128 in gamma 2.4 shown in gamma 2.2: about 120 once; converted twice it moves further.
        for(int c=0;c<3;++c){
            Assert::IsTrue(std::abs(once[c]-direct[c])<=1,L"deinterlaced frame differs from the single-frame ER render");
            Assert::IsTrue(std::abs(direct[c]-twice[c])>=4,L"the captured label should convert twice (fixture check)");
        }
    }
    // P-BILL-3 C8 (red): RenderWithHistoryColor (the VP-V helper around Bill's untouched Render) sets
    // historyColorOverride for its own call only. Were the override left set, Bill's next 5-argument Render would
    // match the entry recorded with it and reuse it; scoped, that call reprocesses (nullptr != the override) and the
    // following one reuses (nullptr on both sides, the Original pathway).
    BEGIN_TEST_METHOD_ATTRIBUTE(HistoryColorOverrideLastsOnlyForItsOwnRenderCall)
        TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
    END_TEST_METHOD_ATTRIBUTE()
    TEST_METHOD(HistoryColorOverrideLastsOnlyForItsOwnRenderCall){
        GpuFixture g;if(!g.Create("HistoryColorOverrideLastsOnlyForItsOwnRenderCall"))return;
        MotionConfig::Settings settings;
        settings.smoothMotion="always";
        settings.deinterlace="off";
        g.Upload(128);
        g.temporal.Begin(settings,24,75,false,0,1,1,0,false);
        Assert::IsTrue(g.temporal.Capture(g.device->gpu,g.input,1));
        auto params=pl_render_default_params;
        params.dither_params=nullptr;
        params.deband_params=nullptr;
        params.peak_detect_params=nullptr;
        pl_color_space other=g.input.color;
        other.transfer=PL_COLOR_TRC_GAMMA28;
        Assert::IsTrue(g.temporal.historyColorOverride==nullptr,L"no override before any render");
        g.temporal.outputPts=0;
        Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(g.temporal,g.renderer,g.input,g.output,params,0,&other));
        Assert::IsTrue(g.temporal.historyColorOverride==nullptr,L"the helper clears its override on return");
        const auto withOverride=g.temporal.ProcessingSnapshot();
        g.temporal.outputPts=.005;
        Assert::IsTrue(g.temporal.Render(g.renderer,g.input,g.output,params,0));
        const auto billCall=g.temporal.ProcessingSnapshot();
        Assert::IsTrue(billCall.sourceRenders>withOverride.sourceRenders,
            L"Bill's 5-argument Render runs without the previous call's override (the entry is reprocessed)");
        g.temporal.outputPts=.010;
        Assert::IsTrue(g.temporal.Render(g.renderer,g.input,g.output,params));
        const auto billAgain=g.temporal.ProcessingSnapshot();
        Assert::AreEqual(billCall.sourceRenders,billAgain.sourceRenders,L"nullptr on both sides: reused");
        Assert::IsTrue(billAgain.sourceReuses>billCall.sourceReuses,L"nullptr on both sides: counted as a reuse");
        Assert::IsTrue(g.temporal.historyColorOverride==nullptr,L"Bill's Render never sets the override");
    }
    // P-BILL-3 C6 (red): the ProcessSource cache is keyed on the history colour. Recorded without an override it is
    // reused only without one; recorded with one it is reused only for an equal colour (any pointer); every change
    // reprocesses. Each step compares with the previous snapshot (derived, no fitted counts).
    BEGIN_TEST_METHOD_ATTRIBUTE(ProcessedSourceCacheIsKeyedOnTheHistoryColor)
        TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
    END_TEST_METHOD_ATTRIBUTE()
    TEST_METHOD(ProcessedSourceCacheIsKeyedOnTheHistoryColor){
        GpuFixture g;if(!g.Create("ProcessedSourceCacheIsKeyedOnTheHistoryColor"))return;
        MotionConfig::Settings settings;
        settings.smoothMotion="always";
        settings.deinterlace="off";
        g.Upload(128);
        g.temporal.Begin(settings,24,75,false,0,1,1,0,false);
        Assert::IsTrue(g.temporal.Capture(g.device->gpu,g.input,1));
        auto params=pl_render_default_params;
        params.dither_params=nullptr;
        params.deband_params=nullptr;
        params.peak_detect_params=nullptr;
        const auto render=[&](double pts,const pl_color_space* color){
            g.temporal.outputPts=pts;
            Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(g.temporal,g.renderer,g.input,g.output,params,0,color));
            Assert::IsTrue(g.temporal.historyColorOverride==nullptr,L"the override is scoped to its call");
            return g.temporal.ProcessingSnapshot();
        };
        const auto first=render(0,nullptr);
        Assert::IsTrue(first.sourceRenders>0,L"the first render processes the source");
        const auto plain=render(.005,nullptr);
        Assert::AreEqual(first.sourceRenders,plain.sourceRenders,L"control: nullptr on both sides is reused");
        Assert::IsTrue(plain.sourceReuses>first.sourceReuses,L"control: counted as a reuse");
        pl_color_space gamma28=g.input.color;
        gamma28.transfer=PL_COLOR_TRC_GAMMA28;
        const auto changed=render(.010,&gamma28);
        Assert::IsTrue(changed.sourceRenders>plain.sourceRenders,L"an entry recorded without an override is not reused with one");
        const pl_color_space sameValue=gamma28;
        const auto same=render(.015,&sameValue);
        Assert::AreEqual(changed.sourceRenders,same.sourceRenders,L"an equal override through another pointer is reused");
        Assert::IsTrue(same.sourceReuses>changed.sourceReuses,L"equal override: counted as a reuse");
        pl_color_space linear=gamma28;
        linear.transfer=PL_COLOR_TRC_LINEAR;
        const auto different=render(.020,&linear);
        Assert::IsTrue(different.sourceRenders>same.sourceRenders,L"a different override is not reused");
        const auto back=render(.025,nullptr);
        Assert::IsTrue(back.sourceRenders>different.sourceRenders,L"an entry recorded with an override is not reused without one");
    }
    // P-BILL-3 R4 LOW (red): a history-colour scope restores the override it replaced, not nullptr, so a nested
    // RenderWithHistoryColor leaves the outer call's override in place. CPU only: Scope and the helper are
    // templates over the renderer type, so a recording stand-in renderer is enough (no device).
    TEST_METHOD(HistoryColorScopeRestoresTheOverrideItReplaced){
        pl_color_space outer=pl_color_space_srgb;
        pl_color_space inner=pl_color_space_srgb;
        inner.transfer=PL_COLOR_TRC_GAMMA28;
        const pl_color_space* slot=nullptr;
        {
            const auto first=Vpv::TemporalHistoryColor::MakeScope(slot,&outer);
            Assert::IsTrue(slot==&outer,L"the scope sets the override");
            {
                const auto second=Vpv::TemporalHistoryColor::MakeScope(slot,&inner);
                Assert::IsTrue(slot==&inner,L"a nested scope sets its own override");
            }
            Assert::IsTrue(slot==&outer,L"leaving the nested scope restores the outer override (not nullptr)");
        }
        Assert::IsTrue(slot==nullptr,L"control: leaving the outer scope restores nullptr (Original state)");
        const pl_color_space* preset=&inner;
        {
            const auto scope=Vpv::TemporalHistoryColor::MakeScope(preset,nullptr);
            Assert::IsTrue(preset==nullptr,L"a nullptr scope clears the override for its duration");
        }
        Assert::IsTrue(preset==&inner,L"a non-null override set before the scope comes back after it");
    }
    TEST_METHOD(NestedRenderWithHistoryColorKeepsTheOuterOverride){
        struct RecordingRenderer {
            const pl_color_space* historyColorOverride=nullptr;
            const pl_color_space* nested=nullptr;
            std::vector<const pl_color_space*> seen;
            bool Render(pl_renderer renderer,const pl_frame& source,const pl_frame& target,
                pl_render_params& params,uint64_t epoch){
                seen.push_back(historyColorOverride);
                if(nested){
                    const pl_color_space* color=nested;
                    nested=nullptr;
                    Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(*this,renderer,source,target,params,epoch,color));
                    seen.push_back(historyColorOverride);
                }
                return true;
            }
        };
        pl_color_space outer=pl_color_space_srgb;
        pl_color_space inner=pl_color_space_srgb;
        inner.transfer=PL_COLOR_TRC_LINEAR;
        RecordingRenderer t;
        t.nested=&inner;
        pl_frame frame{};
        auto params=pl_render_default_params;
        Assert::IsTrue(Vpv::TemporalHistoryColor::RenderWithHistoryColor(t,nullptr,frame,frame,params,0,&outer));
        Assert::AreEqual(size_t(3),t.seen.size(),L"outer call, nested call, outer call after the nested one");
        Assert::IsTrue(t.seen[0]==&outer,L"the outer call sees its override");
        Assert::IsTrue(t.seen[1]==&inner,L"the nested call sees its own override");
        Assert::IsTrue(t.seen[2]==&outer,L"after the nested call returns the outer override is back");
        Assert::IsTrue(t.historyColorOverride==nullptr,L"control: after the outer call the override is nullptr again");
    }
};
