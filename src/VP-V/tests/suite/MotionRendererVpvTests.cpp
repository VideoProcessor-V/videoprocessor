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
#include <vector>
using namespace Microsoft::VisualStudio::CppUnitTestFramework;
namespace {
struct GpuFixture {
    SubtitlePreparationRenderer preparation;
    pl_d3d11 device=nullptr;pl_renderer renderer=nullptr;pl_tex source=nullptr,target=nullptr,clean=nullptr,layer=nullptr,luma=nullptr,chroma=nullptr;
    pl_frame input{},output{},cleanInput{},p010Input{};TemporalRenderer temporal;
    GpuFixture(){
        pl_d3d11_params d{};d.allow_software=true;device=pl_d3d11_create(nullptr,&d);
        Assert::IsTrue(device!=nullptr,L"D3D11 fixture unavailable");renderer=pl_renderer_create(nullptr,device->gpu);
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
    TEST_METHOD(HistoryFramesTakeThePreparedColourWhenGiven){
        GpuFixture g;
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
        Assert::IsTrue(g.temporal.Render(g.renderer,relabelled,g.output,params,0,&relabelled.color));
        const auto firstOverride=read();
        Assert::IsTrue(g.temporal.Render(g.renderer,relabelled,g.output,params,0,&relabelled.color));
        const auto reusedOverride=read();
        // Changing the override invalidates/re-applies the colour label to the retained history.
        Assert::IsTrue(g.temporal.Render(g.renderer,alt,g.output,params,0,&alt.color));
        const auto changedOverride=read();
        // Rendering without an override falls back to the captured sRGB label (distinct by >= 20 codes).
        Assert::IsTrue(g.temporal.Render(g.renderer,relabelled,g.output,params,0,nullptr));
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
    TEST_METHOD(DeinterlacedExtendedRangeConvertsEachFrameOnce){
        GpuFixture g;MotionConfig::Settings settings;settings.deinterlace="force";settings.algorithm="bob";settings.cadence="frame";
        pl_color_space source{};source.primaries=PL_COLOR_PRIM_BT_709;source.transfer=PL_COLOR_TRC_GAMMA24;
        pl_color_space output=source;output.transfer=PL_COLOR_TRC_GAMMA22;
        g.input.color=source;g.output.color=output;
        for(uint64_t i=0;i<3;++i){g.Upload(128);g.temporal.Begin(settings,30,60,false,1,1,i+1,double(i)/30,false);Assert::IsTrue(g.temporal.Capture(g.device->gpu,g.input,i+1));}
        const ExtendedRange::Decision decision=ExtendedRange::Decide(true,ExtendedRange::Settings{},source,output,nullptr,PL_LUT_UNKNOWN);
        Assert::IsTrue(decision.Active()&&decision.convertGamma);
        ExtendedRange::Hooks hooks;std::vector<const pl_hook*> list;pl_frame prepared=g.input;
        ExtendedRange::Prepare(ExtendedRange::ForTemporal(decision,g.temporal.Mixing()),hooks,prepared.color,output,list,true);
        Assert::IsTrue(pl_color_space_equal(&prepared.color,&output));
        auto params=pl_render_default_params;params.dither_params=nullptr;params.deband_params=nullptr;params.peak_detect_params=nullptr;
        params.hooks=list.data();params.num_hooks=static_cast<int>(list.size());
        auto read=[&]{std::vector<unsigned char> pixels(64*64*4);pl_tex_transfer_params r{};r.tex=g.target;r.ptr=pixels.data();
            Assert::IsTrue(pl_tex_download(g.device->gpu,&r));const size_t o=(32*64+32)*4;return std::array<int,3>{pixels[o],pixels[o+1],pixels[o+2]};};
        Assert::IsTrue(pl_render_image(g.renderer,&prepared,&g.output,&params));const auto direct=read();
        g.temporal.outputPts=1./30;
        Assert::IsTrue(g.temporal.Render(g.renderer,prepared,g.output,params,0,&prepared.color));const auto once=read();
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
};
