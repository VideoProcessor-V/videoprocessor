// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// S-16 stage-0 GPU microbenchmark (D3D11 compute, timestamp queries). Standalone: no VP sources.
// Usage: td_bench.exe <out.csv> [iters=300] [familyFilter]
// Env: VP_TEST_ADAPTER=<substring of adapter name> (default NVIDIA).
#define NOMINMAX
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <windows.h>
#include <vector>
#include <string>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cmath>
#include <functional>
#include <map>

using Microsoft::WRL::ComPtr;

static ComPtr<ID3D11Device> g_dev;
static ComPtr<ID3D11DeviceContext> g_ctx;
static std::map<std::string, ComPtr<ID3D11ComputeShader>> g_cs;
static UINT64 g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t Rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 16); }
static float Rf() { return (Rnd() & 0xffffff) / 16777216.0f; }

struct Tex { ComPtr<ID3D11Texture2D> t; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11UnorderedAccessView> uav; UINT w = 0, h = 0; };
struct Buf { ComPtr<ID3D11Buffer> b; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11UnorderedAccessView> uav; };

static UINT BytesPerPixel(DXGI_FORMAT f)
{
    switch (f) { case DXGI_FORMAT_R8_SNORM: return 1;
                 case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_FLOAT: return 2;
                 case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_FLOAT: return 4;
                 default: return 8; }
}
static bool IsFloatFmt(DXGI_FORMAT f) { return f == DXGI_FORMAT_R16_FLOAT || f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_FLOAT; }

static Tex MakeTex(UINT w, UINT h, DXGI_FORMAT fmt)
{
    Tex r; r.w = w; r.h = h;
    UINT bpp = BytesPerPixel(fmt);
    std::vector<uint16_t> data((size_t)w * h * std::max(bpp, 2u) / 2);
    if (bpp == 1) { auto* b8 = (uint8_t*)data.data(); for (size_t i = 0; i < (size_t)w * h; ++i) b8[i] = (uint8_t)Rnd(); }
    bool fl = IsFloatFmt(fmt);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            for (UINT c = 0; c < bpp / 2 && bpp > 1; ++c)
            {
                uint16_t v;
                if (fl) v = (uint16_t)(0x2800 + (Rnd() % 0x1400));           // half floats ~0.03 .. 1.0
                else { float g = 0.15f + 0.6f * (float(x) / w) * (0.5f + 0.5f * float(y) / h);
                       int n = (int)(Rnd() % 700) - 350; int t = (int)(g * 65535.f) + n + (int)c * 900;
                       v = (uint16_t)std::min(65535, std::max(0, t)); }
                data[((size_t)y * w + x) * (bpp / 2) + c] = v;
            }
    D3D11_TEXTURE2D_DESC d = {}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = fmt;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    D3D11_SUBRESOURCE_DATA sd = { data.data(), w * bpp, 0 };
    if (FAILED(g_dev->CreateTexture2D(&d, &sd, &r.t))) { fprintf(stderr, "CreateTexture2D %ux%u fmt %d failed\n", w, h, (int)fmt); exit(2); }
    if (FAILED(g_dev->CreateShaderResourceView(r.t.Get(), nullptr, &r.srv)) || FAILED(g_dev->CreateUnorderedAccessView(r.t.Get(), nullptr, &r.uav)))
    { fprintf(stderr, "view create failed fmt %d\n", (int)fmt); exit(2); }
    return r;
}

static Buf MakeBuf(const std::vector<float>& f4)
{
    Buf r; UINT n = (UINT)(f4.size() / 4);
    D3D11_BUFFER_DESC d = {}; d.ByteWidth = n * 16; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; d.StructureByteStride = 16;
    D3D11_SUBRESOURCE_DATA sd = { f4.data(), 0, 0 };
    if (FAILED(g_dev->CreateBuffer(&d, &sd, &r.b))) { fprintf(stderr, "CreateBuffer failed\n"); exit(2); }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {}; sv.Format = DXGI_FORMAT_UNKNOWN; sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sv.Buffer.NumElements = n;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uv = {}; uv.Format = DXGI_FORMAT_UNKNOWN; uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; uv.Buffer.NumElements = n;
    g_dev->CreateShaderResourceView(r.b.Get(), &sv, &r.srv); g_dev->CreateUnorderedAccessView(r.b.Get(), &uv, &r.uav);
    return r;
}
static Buf MakeRandBuf(UINT n, float lo = 0.f, float hi = 1.f)
{
    std::vector<float> v((size_t)n * 4);
    for (auto& x : v) x = lo + (hi - lo) * Rf();
    return MakeBuf(v);
}

struct Step
{
    std::string name; ID3D11ComputeShader* cs = nullptr;
    ID3D11ShaderResourceView* srv[21] = {}; ID3D11UnorderedAccessView* uav[8] = {};
    UINT gx = 1, gy = 1; double bytesFactor = 0; // x (W*H)
};
static void Run(const Step& s)
{
    g_ctx->CSSetShader(s.cs, nullptr, 0);
    g_ctx->CSSetShaderResources(0, 21, s.srv);
    g_ctx->CSSetUnorderedAccessViews(0, 8, s.uav, nullptr);
    g_ctx->Dispatch(s.gx, s.gy, 1);
}

struct Timing { double med = 0, p10 = 0, p90 = 0, cpuUs = 0; };
static double g_freqCpu = 0;
static double Now() { LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart * 1e6 / g_freqCpu; }
static double Pct(std::vector<double> v, double p) { if (v.empty()) return 0; std::sort(v.begin(), v.end()); return v[(size_t)(p * (v.size() - 1))]; }

static Timing Measure(const std::vector<std::vector<Step>>& seqs, int iters, int warm = 60)
{
    const int B = 25;
    static ComPtr<ID3D11Query> dj[B], t0[B], t1[B];
    if (!dj[0])
    {
        D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }; D3D11_QUERY_DESC qt = { D3D11_QUERY_TIMESTAMP, 0 };
        for (int i = 0; i < B; ++i) { g_dev->CreateQuery(&qd, &dj[i]); g_dev->CreateQuery(&qt, &t0[i]); g_dev->CreateQuery(&qt, &t1[i]); }
    }
    std::vector<double> gpu, cpu;
    int total = warm + iters, it = 0;
    size_t nd = seqs[0].size();
    while (it < total)
    {
        int nb = std::min(B, total - it);
        for (int i = 0; i < nb; ++i)
        {
            double a = Now();
            g_ctx->Begin(dj[i].Get()); g_ctx->End(t0[i].Get());
            for (auto& s : seqs[(it + i) % seqs.size()]) Run(s);
            g_ctx->End(t1[i].Get()); g_ctx->End(dj[i].Get());
            double b = Now();
            if (it + i >= warm) cpu.push_back(b - a);
        }
        g_ctx->Flush();
        for (int i = 0; i < nb; ++i)
        {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d; UINT64 a = 0, b = 0;
            while (g_ctx->GetData(dj[i].Get(), &d, sizeof d, 0) != S_OK) {}
            while (g_ctx->GetData(t0[i].Get(), &a, sizeof a, 0) != S_OK) {}
            while (g_ctx->GetData(t1[i].Get(), &b, sizeof b, 0) != S_OK) {}
            if (!d.Disjoint && it + i >= warm) gpu.push_back((double)(b - a) / d.Frequency * 1000.0);
        }
        it += nb;
    }
    Timing t; t.med = Pct(gpu, 0.5); t.p10 = Pct(gpu, 0.1); t.p90 = Pct(gpu, 0.9); t.cpuUs = Pct(cpu, 0.5) / (double)nd;
    return t;
}

static ID3D11ComputeShader* CS(const char* name) { return g_cs.at(name).Get(); }

static bool CompileAll(const std::wstring& path)
{
    const char* names[] = { "K_nop","K_host","K_evid_alone","K_evid_fused","K_trail","K_warp4","K_down4","K_zncc","K_refine","K_light",
        "K_delta0","K_delta1","K_grainY","K_grainC","K_grainApplyY","K_grainApplyC","K_applyY","K_applyC","K_grainApplyYh","K_grainApplyYs","K_grainApplyY0","K_dbH","K_dbHC","K_dbV","K_dbVC",
        "K_cfl_prep","K_boxH2","K_boxVsolve","K_boxH1","K_boxV1","K_cflapply" };
    for (auto n : names)
    {
        ComPtr<ID3DBlob> blob, err;
        HRESULT hr = D3DCompileFromFile(path.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, n, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
        if (FAILED(hr)) { fprintf(stderr, "compile %s failed: %s\n", n, err ? (const char*)err->GetBufferPointer() : "(no message)"); return false; }
        ComPtr<ID3D11ComputeShader> cs;
        if (FAILED(g_dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs))) { fprintf(stderr, "CreateComputeShader %s failed\n", n); return false; }
        g_cs[n] = cs;
    }
    return true;
}

struct CBData
{
    UINT W, H, frame, nBlk, W2, H2, W4, H4, BXn, BYn, nD1, d1Tiles, BX4n, BY4n, tilesX16, nBlk32, BX32, BY32, BX8, pad0;
    float cells[128 * 4];
};

static UINT CeilDiv(UINT a, UINT b) { return (a + b - 1) / b; }

struct Res
{
    UINT W, H, W2, H2, W4, H4, BXn, BYn, nBlk, BX4n, BY4n, tilesX, tilesY, BX32, BY32, nBlk32, BX8, BY8, nD1, d1Tiles, d1Rows;
    Tex Y[3], C[3], Yo, Co, OY, OC, TmpY, TmpC;
    Tex R4Y, R4C, P4Y, P4C, O4Y, O4C;
    Tex SA0, SA1, SB0, SB1, ABa, ABb, ABout;
    Tex D0Y, D0C, Atlas, AtlasH, AtlasS;
    Tex NopA, NopB, WMap;
    Buf trailPrev, trailCur, bW, lightPrev, lightCur, bZ, evPrev, evCur, refOut;
    ComPtr<ID3D11Buffer> cb;
};

static void BuildRes(Res& R, UINT W, UINT H)
{
    R.W = W; R.H = H; R.W2 = W / 2; R.H2 = H / 2; R.W4 = W / 4; R.H4 = H / 4;
    R.BXn = CeilDiv(W, 16); R.BYn = CeilDiv(H, 16); R.nBlk = R.BXn * R.BYn;
    R.BX4n = CeilDiv(R.W4, 8); R.BY4n = CeilDiv(R.H4, 8);
    R.tilesX = CeilDiv(R.W4, 16); R.tilesY = CeilDiv(R.H4, 16);
    R.BX32 = CeilDiv(W, 32); R.BY32 = CeilDiv(H, 32); R.nBlk32 = R.BX32 * R.BY32;
    R.BX8 = W / 8; R.BY8 = H / 8;
    R.nD1 = R.nBlk * 3 / 10; R.d1Tiles = R.BXn; R.d1Rows = CeilDiv(R.nD1, R.d1Tiles);
    for (int i = 0; i < 3; ++i) { R.Y[i] = MakeTex(W, H, DXGI_FORMAT_R16_UNORM); R.C[i] = MakeTex(R.W2, R.H2, DXGI_FORMAT_R16G16_UNORM); }
    R.Yo = MakeTex(W, H, DXGI_FORMAT_R16_UNORM); R.Co = MakeTex(R.W2, R.H2, DXGI_FORMAT_R16G16_UNORM);
    R.OY = MakeTex(W, H, DXGI_FORMAT_R16_UNORM); R.OC = MakeTex(R.W2, R.H2, DXGI_FORMAT_R16G16_UNORM);
    R.TmpY = MakeTex(W, H, DXGI_FORMAT_R16_UNORM); R.TmpC = MakeTex(R.W2, R.H2, DXGI_FORMAT_R16G16_UNORM);
    R.R4Y = MakeTex(R.W4, R.H4, DXGI_FORMAT_R16_UNORM); R.R4C = MakeTex(R.W4, R.H4, DXGI_FORMAT_R16G16_UNORM);
    R.P4Y = MakeTex(R.W4, R.H4, DXGI_FORMAT_R16_UNORM); R.P4C = MakeTex(R.W4, R.H4, DXGI_FORMAT_R16G16_UNORM);
    R.O4Y = MakeTex(R.W4, R.H4, DXGI_FORMAT_R16_UNORM); R.O4C = MakeTex(R.W4, R.H4, DXGI_FORMAT_R16G16_UNORM);
    DXGI_FORMAT f4 = DXGI_FORMAT_R16G16B16A16_FLOAT;
    R.SA0 = MakeTex(R.W4, R.H4, f4); R.SA1 = MakeTex(R.W4, R.H4, f4); R.SB0 = MakeTex(R.W4, R.H4, f4); R.SB1 = MakeTex(R.W4, R.H4, f4);
    R.ABa = MakeTex(R.W4, R.H4, f4); R.ABb = MakeTex(R.W4, R.H4, f4); R.ABout = MakeTex(R.W4, R.H4, f4);
    R.D0Y = MakeTex(R.W4, R.H4, DXGI_FORMAT_R16_FLOAT); R.D0C = MakeTex(R.W4, R.H4, DXGI_FORMAT_R16G16_FLOAT);
    R.Atlas = MakeTex(R.d1Tiles * 16, R.d1Rows * 16, DXGI_FORMAT_R16_FLOAT);
    R.WMap = MakeTex(R.BXn, R.BYn, DXGI_FORMAT_R16_FLOAT); R.NopA = MakeTex(64, 64, f4); R.NopB = MakeTex(64, 64, f4);

    // trail: near-identity affine per block
    std::vector<float> tr((size_t)R.nBlk * 8);
    for (UINT b = 0; b < R.nBlk; ++b)
    { float* p = &tr[b * 8]; p[0] = 1.f + 0.002f * (Rf() - .5f); p[1] = 0.002f * (Rf() - .5f); p[2] = 0.002f * (Rf() - .5f); p[3] = 1.f + 0.002f * (Rf() - .5f);
      p[4] = 3.f * (Rf() - .5f); p[5] = 3.f * (Rf() - .5f); p[6] = 0.1f; p[7] = 0.f; }
    R.trailPrev = MakeBuf(tr); R.trailCur = MakeBuf(tr);
    // block weights: x=w0 y=w1 z=slot(-1) w=flag; Delta1 slot s -> block (s*10)/3
    std::vector<float> bw((size_t)R.nBlk * 4);
    for (UINT b = 0; b < R.nBlk; ++b) { bw[b * 4] = 0.5f + 0.5f * Rf(); bw[b * 4 + 1] = 0.5f + 0.5f * Rf(); bw[b * 4 + 2] = -1.f; bw[b * 4 + 3] = -1.f; }
    for (UINT s = 0; s < R.nD1; ++s) { size_t o = ((size_t)s * 10 / 3) * 4; bw[o + 2] = (float)((s % R.d1Tiles) * 16); bw[o + 3] = (float)((s / R.d1Tiles) * 16); }
    R.bW = MakeBuf(bw);
    UINT tiles = R.tilesX * R.tilesY;
    std::vector<float> lt((size_t)tiles * 8);
    for (UINT t = 0; t < tiles; ++t) { float* p = &lt[t * 8]; p[0] = 1.f + 0.05f * (Rf() - .5f); p[1] = 0.01f * (Rf() - .5f); p[2] = 0.5f; p[3] = 0; p[4] = 0.01f * (Rf() - .5f); p[5] = 0.01f * (Rf() - .5f); p[6] = p[7] = 0; }
    R.lightPrev = MakeBuf(lt); R.lightCur = MakeBuf(lt);
    std::vector<float> z((size_t)R.BX4n * R.BY4n * 4);
    for (size_t i = 0; i < z.size(); i += 4) { z[i] = 0.4f + 0.6f * Rf(); z[i + 1] = 0.01f * Rf(); z[i + 2] = 0; z[i + 3] = 0; }
    R.bZ = MakeBuf(z);
    R.evPrev = MakeRandBuf(R.BX8 * R.BY8); R.evCur = MakeRandBuf(R.BX8 * R.BY8);
    R.refOut = MakeRandBuf(R.nBlk32);

    CBData cb = {}; cb.W = W; cb.H = H; cb.frame = 5; cb.nBlk = R.nBlk; cb.W2 = R.W2; cb.H2 = R.H2; cb.W4 = R.W4; cb.H4 = R.H4;
    cb.BXn = R.BXn; cb.BYn = R.BYn; cb.nD1 = R.nD1; cb.d1Tiles = R.d1Tiles; cb.BX4n = R.BX4n; cb.BY4n = R.BY4n; cb.tilesX16 = R.tilesX;
    cb.nBlk32 = R.nBlk32; cb.BX32 = R.BX32; cb.BY32 = R.BY32; cb.BX8 = R.BX8;
    for (int c = 0; c < 64; ++c)
    { float* a = &cb.cells[c * 8]; a[0] = 1.f + 0.003f * (Rf() - .5f); a[1] = 0.003f * (Rf() - .5f); a[2] = 0.003f * (Rf() - .5f); a[3] = 1.f + 0.003f * (Rf() - .5f);
      a[4] = 2.f * (Rf() - .5f); a[5] = 2.f * (Rf() - .5f); a[6] = 0.05f; a[7] = 0; }
    D3D11_BUFFER_DESC d = {}; d.ByteWidth = sizeof(CBData); d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA sd = { &cb, 0, 0 };
    g_dev->CreateBuffer(&d, &sd, &R.cb);
}

// ---- step builder ----
using SrvList = std::vector<std::pair<int, ID3D11ShaderResourceView*>>;
using UavList = std::vector<std::pair<int, ID3D11UnorderedAccessView*>>;
static Step S(const char* name, const char* cs, const SrvList& s, const UavList& u, UINT gx, UINT gy, double bytesFactor)
{
    Step st; st.name = name; st.cs = CS(cs); st.gx = gx; st.gy = gy; st.bytesFactor = bytesFactor;
    for (auto& p : s) st.srv[p.first] = p.second;
    for (auto& p : u) st.uav[p.first] = p.second;
    return st;
}
#define SV(t) (t).srv.Get()
#define UV(t) (t).uav.Get()

using Family = std::function<std::vector<Step>(Res&, int)>;

// slot-dependent steps
static Step st_host(Res& R, int s) { return S("host_filter", "K_host", { {0, SV(R.Y[s])} }, { {0, UV(R.OY)} }, R.W / 8, R.H / 8, 4.0); }
static Step st_evid_fused(Res& R, int s) { return S("evidence_fused", "K_evid_fused", { {0, SV(R.Y[s])}, {20, R.evPrev.srv.Get()} }, { {0, UV(R.OY)}, {4, R.evCur.uav.Get()} }, R.W / 8, R.H / 8, 4.3); }
static Step st_evid_alone(Res& R, int s) { return S("evidence_alone", "K_evid_alone", { {0, SV(R.Y[s])}, {20, R.evPrev.srv.Get()} }, { {4, R.evCur.uav.Get()} }, R.W / 8, R.H / 8, 2.3); }
static Step st_trail(Res& R, int) { return S("trail_compose", "K_trail", { {13, R.trailPrev.srv.Get()} }, { {4, R.trailCur.uav.Get()} }, CeilDiv(R.nBlk, 64), 1, 0.25); }
static Step st_warp4(Res& R, int) { return S("trail_warp_B0", "K_warp4", { {13, R.trailCur.srv.Get()}, {17, SV(R.O4Y)}, {18, SV(R.O4C)} }, { {6, UV(R.P4Y)}, {7, UV(R.P4C)} }, CeilDiv(R.W4, 8), CeilDiv(R.H4, 8), 0.75); }
static Step st_down4(Res& R, int s) { return S("downsample_B0", "K_down4", { {0, SV(R.Y[s])}, {1, SV(R.C[s])} }, { {6, UV(R.R4Y)}, {7, UV(R.R4C)} }, CeilDiv(R.W4, 8), CeilDiv(R.H4, 8), 3.375); }
static Step st_zncc(Res& R, int) { return S("zncc_1_4", "K_zncc", { {4, SV(R.R4Y)}, {5, SV(R.R4C)}, {6, SV(R.P4Y)}, {7, SV(R.P4C)} }, { {4, R.refOut.uav.Get()} }, R.BX4n, R.BY4n, 0.75); }
static Step st_refine(Res& R, int s) { return S("refine_P3r_14pct", "K_refine", { {0, SV(R.Y[s])}, {2, SV(R.Yo)} }, { {5, R.refOut.uav.Get()} }, std::max(1u, R.nBlk32 / 7), 1, 0.56); }
static Step st_light(Res& R, int) { return S("lighting_fit_1_4", "K_light", { {4, SV(R.R4Y)}, {5, SV(R.R4C)}, {6, SV(R.P4Y)}, {7, SV(R.P4C)}, {15, R.lightPrev.srv.Get()} }, { {4, R.lightCur.uav.Get()} }, R.tilesX, R.tilesY, 0.8); }
static Step st_delta0(Res& R, int) { return S("delta0_1_4", "K_delta0", { {4, SV(R.R4Y)}, {5, SV(R.R4C)}, {6, SV(R.P4Y)}, {7, SV(R.P4C)}, {14, R.bW.srv.Get()}, {15, R.lightCur.srv.Get()}, {19, R.bZ.srv.Get()} },
    { {6, UV(R.D0Y)}, {7, UV(R.D0C)} }, CeilDiv(R.W4, 8), CeilDiv(R.H4, 8), 1.125); }
static Step st_delta1(Res& R, int s) { return S("delta1_fullres_30pct", "K_delta1", { {0, SV(R.Y[s])}, {2, SV(R.Yo)}, {13, R.trailCur.srv.Get()}, {14, R.bW.srv.Get()} }, { {6, UV(R.Atlas)} }, R.nD1, 1, 1.8); }
static Step st_grainY(Res& R, int s) { return S("grain_Y", "K_grainY", { {0, SV(R.Y[s])} }, { {0, UV(R.OY)} }, R.W / 8, R.H / 8, 4.0); }
static Step st_grainC(Res& R, int s) { return S("grain_C", "K_grainC", { {1, SV(R.C[s])} }, { {1, UV(R.OC)} }, R.W2 / 8, R.H2 / 8, 2.0); }
static SrvList applyY(Res& R, int s) { return { {0, SV(R.Y[s])}, {10, SV(R.D0Y)}, {12, SV(R.Atlas)}, {14, R.bW.srv.Get()}, {16, SV(R.WMap)} }; }
static SrvList applyC(Res& R, int s) { return { {1, SV(R.C[s])}, {11, SV(R.D0C)}, {16, SV(R.WMap)} }; }
static Step st_gaY(Res& R, int s) { return S("grain+apply_Y", "K_grainApplyY", applyY(R, s), { {0, UV(R.OY)} }, R.W / 8, R.H / 8, 4.75); }
static Step st_gaC(Res& R, int s) { return S("grain+apply_C", "K_grainApplyC", applyC(R, s), { {1, UV(R.OC)} }, R.W2 / 8, R.H2 / 8, 2.25); }
static SrvList applyYv(Res& R, int s, Tex& atlas) { return { {0, SV(R.Y[s])}, {10, SV(R.D0Y)}, {12, SV(atlas)}, {14, R.bW.srv.Get()} }; }
static Step st_gaYh(Res& R, int s) { return S("grain+apply_Y_B1half", "K_grainApplyYh", applyYv(R, s, R.AtlasH), { {0, UV(R.OY)} }, R.W / 8, R.H / 8, 4.4); }
static Step st_gaYs(Res& R, int s) { return S("grain+apply_Y_B1snorm", "K_grainApplyYs", applyYv(R, s, R.AtlasS), { {0, UV(R.OY)} }, R.W / 8, R.H / 8, 4.5); }
static Step st_gaY0(Res& R, int s) { return S("grain+apply_Y_noB1", "K_grainApplyY0", { {0, SV(R.Y[s])}, {10, SV(R.D0Y)} }, { {0, UV(R.OY)} }, R.W / 8, R.H / 8, 4.1); }
static Step st_apY(Res& R, int s) { return S("apply_Y", "K_applyY", applyY(R, s), { {0, UV(R.OY)} }, R.W / 8, R.H / 8, 4.75); }
static Step st_apC(Res& R, int s) { return S("apply_C", "K_applyC", applyC(R, s), { {1, UV(R.OC)} }, R.W2 / 8, R.H2 / 8, 2.25); }
static Step st_dbH(Res& R, int s) { return S("deband_H_Y", "K_dbH", { {0, SV(R.Y[s])} }, { {0, UV(R.TmpY)} }, CeilDiv(R.W, 128), R.H, 4.0); }
static Step st_dbV(Res& R, int s) { return S("deband_V_clamp_Y", "K_dbV", { {0, SV(R.Y[s])}, {2, SV(R.TmpY)} }, { {0, UV(R.OY)} }, CeilDiv(R.W, 16), CeilDiv(R.H, 16), 6.0); }
static Step st_dbHC(Res& R, int s) { return S("deband_H_C", "K_dbHC", { {1, SV(R.C[s])} }, { {1, UV(R.TmpC)} }, CeilDiv(R.W2, 128), R.H2, 2.0); }
static Step st_dbVC(Res& R, int s) { return S("deband_V_clamp_C", "K_dbVC", { {1, SV(R.C[s])}, {3, SV(R.TmpC)} }, { {1, UV(R.OC)} }, CeilDiv(R.W2, 16), CeilDiv(R.H2, 16), 3.0); }
static Step st_cprep(Res& R, int s) { return S("cfl_prep", "K_cfl_prep", { {0, SV(R.Y[s])}, {1, SV(R.C[s])} }, { {2, UV(R.SA0)}, {3, UV(R.SA1)} }, CeilDiv(R.W4, 8), CeilDiv(R.H4, 8), 4.0); }
static Step st_cbh2(Res& R, int) { return S("cfl_boxH_stats", "K_boxH2", { {8, SV(R.SA0)}, {9, SV(R.SA1)} }, { {2, UV(R.SB0)}, {3, UV(R.SB1)} }, CeilDiv(R.W4, 8), CeilDiv(R.H4, 8), 2.0); }
static Step st_cbvs(Res& R, int) { return S("cfl_boxV_solve", "K_boxVsolve", { {8, SV(R.SB0)}, {9, SV(R.SB1)} }, { {2, UV(R.ABa)} }, CeilDiv(R.W4, 8), CeilDiv(R.H4, 8), 1.5); }
static Step st_cbh1(Res& R, int) { return S("cfl_boxH_ab", "K_boxH1", { {8, SV(R.ABa)} }, { {2, UV(R.ABb)} }, CeilDiv(R.W4, 8), CeilDiv(R.H4, 8), 1.0); }
static Step st_cbv1(Res& R, int) { return S("cfl_boxV_ab", "K_boxV1", { {8, SV(R.ABb)} }, { {2, UV(R.ABout)} }, CeilDiv(R.W4, 8), CeilDiv(R.H4, 8), 1.0); }
static Step st_capply(Res& R, int s) { return S("cfl_apply", "K_cflapply", { {0, SV(R.Y[s])}, {1, SV(R.C[s])}, {13, R.trailCur.srv.Get()}, {14, R.bW.srv.Get()}, {16, SV(R.ABout)} }, { {1, UV(R.OC)} }, CeilDiv(R.W2, 8), CeilDiv(R.H2, 8), 4.5); }

typedef Step (*StepFn)(Res&, int);
struct FamDef { const char* name; std::vector<StepFn> steps; };

static std::vector<FamDef> Families()
{
    return {
        { "P01_host_only", { st_host } },
        { "P01_fused", { st_evid_fused } },
        { "P01_standalone", { st_evid_alone } },
        { "P03_trail", { st_trail, st_warp4 } },
        { "P04_fieldA", { st_down4, st_zncc, st_refine } },
        { "P05_lighting", { st_light } },
        { "P08_delta", { st_delta0, st_delta1 } },
        { "P10_host_grain", { st_grainY, st_grainC } },
        { "P10_fused", { st_gaY, st_gaC } },
        { "P10_standalone", { st_apY, st_apC } },
        { "P10v_noB1", { st_gaY0, st_gaC } },
        { "P10v_B1half", { st_gaYh, st_gaC } },
        { "P10v_B1snorm", { st_gaYs, st_gaC } },
        { "P11_deband", { st_dbH, st_dbV, st_dbHC, st_dbVC } },
        { "P13_cfl_fit", { st_cprep, st_cbh2, st_cbvs, st_cbh1, st_cbv1 } },
        { "P17_cfl_apply", { st_capply } },
        { "CHAIN_stage0_fused", { st_evid_fused, st_trail, st_warp4, st_down4, st_zncc, st_refine, st_light, st_delta0, st_delta1, st_gaY, st_gaC, st_capply } },
        { "CHAIN_hosts_only", { st_host, st_grainY, st_grainC } },
        { "CHAIN_stage0_standalone", { st_evid_alone, st_trail, st_warp4, st_down4, st_zncc, st_refine, st_light, st_delta0, st_delta1, st_apY, st_apC, st_capply } },
    };
}

static std::vector<std::vector<Step>> MakeSeqs(Res& R, const std::vector<StepFn>& fns)
{
    std::vector<std::vector<Step>> out(3);
    for (int s = 0; s < 3; ++s) for (auto f : fns) out[s].push_back(f(R, s));
    return out;
}

static void BindCommon(Res& R)
{
    ID3D11Buffer* cb = R.cb.Get(); g_ctx->CSSetConstantBuffers(0, 1, &cb);
}

static void Burn(Res& R)
{
    auto seqs = MakeSeqs(R, { st_host, st_grainY, st_dbH, st_dbV });
    Measure(seqs, 400, 0);
}

int main(int argc, char** argv)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_freqCpu = (double)f.QuadPart;
    if (argc < 2) { fprintf(stderr, "usage: td_bench out.csv [iters] [familyFilter]\n"); return 1; }
    int iters = argc > 2 ? atoi(argv[2]) : 300;
    std::string filter = argc > 3 ? argv[3] : "";
    SYSTEM_POWER_STATUS sp = {};
    if (GetSystemPowerStatus(&sp) && sp.ACLineStatus == 0) { fprintf(stderr, "on battery: refusing to run GPU benchmark\n"); return 3; }

    const char* want = getenv("VP_TEST_ADAPTER"); std::string wantS = want && *want ? want : "NVIDIA";
    ComPtr<IDXGIFactory1> fac; CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&fac);
    ComPtr<IDXGIAdapter1> ad, pick; std::string adName;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; ++i)
    {
        DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d); char nm[256]; WideCharToMultiByte(CP_ACP, 0, d.Description, -1, nm, 256, 0, 0);
        printf("adapter %u: %s\n", i, nm);
        if (!pick && std::string(nm).find(wantS) != std::string::npos) { pick = ad; adName = nm; }
    }
    if (!pick) { fprintf(stderr, "no adapter matching '%s'\n", wantS.c_str()); return 4; }
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx))) { fprintf(stderr, "device create failed\n"); return 5; }
    printf("using %s\n", adName.c_str());
    DXGI_FORMAT fmts[] = { DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT };
    for (auto fm : fmts)
    {
        UINT sup = 0; g_dev->CheckFormatSupport(fm, &sup);
        UINT sup2 = 0;
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2 = { fm, 0 }; g_dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof fs2); sup2 = fs2.OutFormatSupport2;
        if (!(sup2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) || !(sup2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) && false) { fprintf(stderr, "format %d lacks typed UAV store\n", (int)fm); return 6; }
    }

    // locate the shader file next to the exe, else the source dir
    char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH); std::string dir = exe; dir = dir.substr(0, dir.find_last_of("\\/") + 1);
    std::string hl = dir + "td_bench.hlsl"; if (GetFileAttributesA(hl.c_str()) == INVALID_FILE_ATTRIBUTES) hl = dir + "..\\td_bench.hlsl";
    std::wstring wh(hl.begin(), hl.end());
    if (!CompileAll(wh)) return 7;

    D3D11_SAMPLER_DESC sdsc = {}; sdsc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sdsc.AddressU = sdsc.AddressV = sdsc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sdsc.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> samp; g_dev->CreateSamplerState(&sdsc, &samp); ID3D11SamplerState* sp1 = samp.Get(); g_ctx->CSSetSamplers(0, 1, &sp1);

    FILE* csv = fopen(argv[1], "w"); if (!csv) { fprintf(stderr, "cannot open csv\n"); return 8; }
    fprintf(csv, "adapter,res,family,step,ndisp,gpu_med_ms,gpu_p10_ms,gpu_p90_ms,cpu_us_per_dispatch,bytes_MB,GBps\n");

    UINT dims[2][2] = { {1920, 1080}, {3840, 2160} };
    for (auto& dm : dims)
    {
        char resName[32]; sprintf(resName, "%ux%u", dm[0], dm[1]);
        Res R; BuildRes(R, dm[0], dm[1]); BindCommon(R);
        Burn(R);
        for (auto& fam : Families())
        {
            if (!filter.empty() && std::string(fam.name).find(filter) == std::string::npos) continue;
            auto seqs = MakeSeqs(R, fam.steps);
            Timing t = Measure(seqs, iters);
            double bytes = 0; for (auto& s : seqs[0]) bytes += s.bytesFactor * (double)R.W * R.H;
            printf("%s %-26s ALL  gpu %.4f ms (p10 %.4f p90 %.4f) cpu %.1f us/disp\n", resName, fam.name, t.med, t.p10, t.p90, t.cpuUs);
            fprintf(csv, "%s,%s,%s,ALL,%zu,%.5f,%.5f,%.5f,%.2f,%.2f,%.1f\n", adName.c_str(), resName, fam.name, seqs[0].size(), t.med, t.p10, t.p90, t.cpuUs, bytes / 1e6, bytes / 1e6 / t.med);
            if (seqs[0].size() > 1 && std::string(fam.name).rfind("CHAIN", 0) != 0)
                for (size_t k = 0; k < seqs[0].size(); ++k)
                {
                    std::vector<std::vector<Step>> one(3);
                    for (int s = 0; s < 3; ++s) one[s].push_back(seqs[s][k]);
                    Timing ts = Measure(one, iters);
                    double b = seqs[0][k].bytesFactor * (double)R.W * R.H;
                    printf("%s   %-24s %-20s gpu %.4f ms\n", resName, fam.name, seqs[0][k].name.c_str(), ts.med);
                    fprintf(csv, "%s,%s,%s,%s,1,%.5f,%.5f,%.5f,%.2f,%.2f,%.1f\n", adName.c_str(), resName, fam.name, seqs[0][k].name.c_str(), ts.med, ts.p10, ts.p90, ts.cpuUs, b / 1e6, b / 1e6 / ts.med);
                }
        }
        if (filter.empty() || std::string("OVH").find(filter) != std::string::npos || filter == "OVH")
        {
            // dispatch overhead: dependent trivial dispatches (A->B, B->A ...), 1 and 128 long
            auto mk = [&](int n) { std::vector<std::vector<Step>> q(1); for (int i = 0; i < n; ++i)
                q[0].push_back(i % 2 ? S("nopBA", "K_nop", { {8, SV(R.NopB)} }, { {2, UV(R.NopA)} }, 8, 8, 0) : S("nopAB", "K_nop", { {8, SV(R.NopA)} }, { {2, UV(R.NopB)} }, 8, 8, 0)); return q; };
            Timing n1 = Measure(mk(1), 600), n128 = Measure(mk(128), 300);
            double gap = (n128.med - n1.med) / 127.0 * 1000.0;   // us per additional dependent dispatch
            printf("%s OVH nop1 %.4f ms, nop128 %.4f ms -> %.2f us GPU per added dependent dispatch, cpu %.2f us/disp (full 21/8 binding)\n", resName, n1.med, n128.med, gap, n128.cpuUs);
            fprintf(csv, "%s,%s,OVH,nop1,1,%.5f,%.5f,%.5f,%.2f,0,0\n", adName.c_str(), resName, n1.med, n1.p10, n1.p90, n1.cpuUs);
            fprintf(csv, "%s,%s,OVH,nop128,128,%.5f,%.5f,%.5f,%.2f,0,0\n", adName.c_str(), resName, n128.med, n128.p10, n128.p90, n128.cpuUs);
            fprintf(csv, "%s,%s,OVH,gpu_gap_us_per_dispatch,127,%.3f,0,0,0,0,0\n", adName.c_str(), resName, gap);
            // CPU-only: minimal-binding dispatch cost
            std::vector<double> reps;
            for (int rep = 0; rep < 7; ++rep)
            {
                const int N = 1000; double a = Now();
                for (int i = 0; i < N; ++i) { g_ctx->CSSetShader(CS("K_nop"), nullptr, 0); ID3D11ShaderResourceView* sv = SV(i % 2 ? R.NopB : R.NopA); ID3D11UnorderedAccessView* uv = UV(i % 2 ? R.NopA : R.NopB);
                    g_ctx->CSSetShaderResources(8, 1, &sv); g_ctx->CSSetUnorderedAccessViews(2, 1, &uv, nullptr); g_ctx->Dispatch(8, 8, 1); if ((i & 63) == 63) g_ctx->Flush(); }
                double b = Now(); g_ctx->Flush(); reps.push_back((b - a) / N);
            }
            printf("%s OVH cpu minimal-binding %.2f us/dispatch\n", resName, Pct(reps, 0.5));
            fprintf(csv, "%s,%s,OVH,cpu_minimal_binding_us,1000,%.3f,0,0,0,0,0\n", adName.c_str(), resName, Pct(reps, 0.5));
        }
    }
    fclose(csv);
    return 0;
}
