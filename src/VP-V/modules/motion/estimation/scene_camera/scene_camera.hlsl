// Scene camera (CAMERA-BUILD-SPEC-2, Step 4), D3D11_1 compute.
// Exact arithmetic of card.hlsl (33 shaders) + 4 [NEW] shaders (LoadVec, LoadMatcher, Check, Write) = 37 entry points,
// black-bar Identity.picture gating in inb()/Hold/Rows/List/Tries (byte-equal on full picture area),
// unused overlay block mask prep (OverlayMask / useMask), and div-by-zero / finite / silent-residual guards.
//
// Spec Section 6 semantics (mandatory contract for all future readers):
// "Moves with camera" is a hint, never "behind"; no mark means nothing. On moving things the block
// vector is the thing's motion, not the wall's. The error is a decision number, not an error map.
#define BW 120
#define BH 67
#define NB 8040
#define CWD 240
#define CHT 135
#define INFV 1e9
cbuffer C0 : register(b0) { float W, H; int slot, lag; int P0i, P1i, P2i, P3i; float useP, chain, hasPrev, dummy; };
cbuffer C1 : register(b1) { int picX0, picY0, picX1, picY1; int hasPicRect, useMask, trustMode, silentOut; };
Texture2D<float> A : register(t0); Texture2D<float> B : register(t1); Texture2D<float> As : register(t2); Texture2D<float> Bs : register(t3); Texture2D<float2> GB : register(t4); Texture2D<float2> GA : register(t5);
Texture2D<float> Src : register(t6);
StructuredBuffer<uint> OverlayMask : register(t7);
Texture2D<int2> NvofFwd : register(t8);
Texture2D<int2> NvofBwd : register(t9);
Texture2D<float4> MatcherIn : register(t10);
SamplerState L0 : register(s0);
RWStructuredBuffer<float4> Vec : register(u0);     // cells, 5 slots: fwd.xy bwd.xy (px shown)
RWStructuredBuffer<float4> Bm : register(u1);      // block: fwd mean.xy, weight mean, sum of weights | +NB: minus backward mean.xy, weight mean
RWStructuredBuffer<float4> Vl : register(u2);      // 5 slots: local motion.xy, used share, spread
RWStructuredBuffer<uint> MH : register(u3);        // 2 copies: bit0 testable, bit1 holds
RWStructuredBuffer<float> S : register(u4);        // solid, 2 copies; +2NB: row counts (+67 solid, +68 ok, +69 measured)
RWStructuredBuffer<float> Hs : register(u5);       // state: 0..8 camera, 9 cost best, 20..28 working, 30 bright, 31 scale, 40..48 prev cam, 49 prev valid, 50..58 inv, 60..66 stats, 124 cur valid, 125 measured, 126 solid
RWStructuredBuffer<float4> Tr : register(u6);      // tries
RWStructuredBuffer<float> Ps : register(u7);       // partial sums, 64 per group
RWStructuredBuffer<float4> Gs : register(u8);      // structure numbers
RWStructuredBuffer<float4> Ui : register(u9);      // matcher vector.xy
RWStructuredBuffer<float4> Co : register(u10);     // costs u, F, out
RWStructuredBuffer<float4> JR : register(u11);     // 2 per block: J.xyz ; R.xy, own noise
RWStructuredBuffer<float4> T : register(u12);      // levels: 2 per block (Jw, w ; JRw, on, inf) x 4
RWStructuredBuffer<float4> Pi : register(u13);     // 3 per block: info.xyz ; acc.xy ; weight, chi, plane share
RWStructuredBuffer<float4> Out : register(u14);    // fused.xy, stated error, taken
RWStructuredBuffer<float4> Rg : register(u15);     // ring values 2 per block (+4NB: previous backward residual)
RWTexture2D<float> Dst : register(u16);
RWTexture2D<float2> Dg : register(u17);
RWTexture2D<float4> FieldOut : register(u18);      // 120 x 68 corrected matcher field (row 68 untouched)
RWTexture2D<float4> AuxOut : register(u19);        // 120 x 68 auxiliary: r=statedErrorPx, g=marks(1|2|4|8), b=0(reserved thingId), a=0(reserved repairedMask)
RWByteAddressBuffer SummaryOut : register(u20);    // 3 uints: [0]=activeBlocks, [4]=replacedBlocks, [8]=onPlaneBlocks
#define PI 3.14159265
static const float KN=10.0, KQ=0.15, KQG=0.1, KQF=0.45, KSN=0.6, KC=0.5, KAP=1.0, NU=0.05, S00=0.1, S0K=2.0, CAPV=3.0, OWN=9.0, ETA=0.3, GLOB=0.5, S1=0.2, MQ=0.5, CHI1=6.0, PRI=0.3, PN=5.0, CSAT=25.0, BETA=0.4, QP=0.4, QPR=0.1, CCAP=15.0, CN=1.0, VA=0.05, VB=0.3, PGAM=1.5, CJ=14.0, PM0=0.6, PM1=0.6, PM2=0.45, PM3=0.3, PM4=0.3, PMO=0.5, SEQ=0.5, PMH=0.7, PG0=0.8, PG1=0.95;
float2 ctr(int2 p) { return (float2(p) + .5) * 16. - .5 * float2(W, H); }
int id(int2 p) { return p.y * BW + p.x; }
bool inGrid(int2 p) { return p.x >= 0 && p.y >= 0 && p.x < BW && p.y < BH; }
bool inb(int2 p) {
  if (!inGrid(p)) return false;
  if (hasPicRect != 0 && (p.x < picX0 || p.y < picY0 || p.x >= picX1 || p.y >= picY1)) return false;
  if (useMask != 0 && OverlayMask[id(p)] != 0u) return false;
  return true;
}
float pic(Texture2D<float> t, float2 q) { return t.SampleLevel(L0, (q + .5) / float2(960, 540), 0) * 255.; }
float2 cam(int o, float2 x) {
  float w = Hs[o+6]*x.x + Hs[o+7]*x.y + Hs[o+8];
  if (!(abs(w) > 1e-30)) return float2(0, 0);
  return float2(Hs[o]*x.x + Hs[o+1]*x.y + Hs[o+2], Hs[o+3]*x.x + Hs[o+4]*x.y + Hs[o+5]) / w - x;
}
float3 inv(float3 m) { float d = max(m.x*m.z - m.y*m.y, 1e-9); return float3(m.z, -m.y, m.x) / d; }
float2 mv(float3 m, float2 r) { return float2(m.x*r.x + m.y*r.y, m.y*r.x + m.z*r.y); }
float qf(float3 m, float2 r) { return m.x*r.x*r.x + 2*m.y*r.x*r.y + m.z*r.y*r.y; }
float det(float3 m) { return max(m.x*m.z - m.y*m.y, 1e-12); }

// ---------- [NEW] Load x 2: NVIDIA vectors (240x135 S10.5 -> 1080p px) and matcher field (120x68, row 68 untouched)
[numthreads(8,8,1)] void LoadVec(int3 p : SV_DispatchThreadID) {
  if (p.x >= CWD || p.y >= CHT) return;
  int2 f = NvofFwd.Load(int3(p.xy, 0));
  int2 b = NvofBwd.Load(int3(p.xy, 0));
  static const float kS105ToRefPx = 2.0 / 32.0;
  Vec[slot*CWD*CHT + p.y*CWD + p.x] = float4(float2(f) * kS105ToRefPx, float2(b) * kS105ToRefPx);
}
[numthreads(8,8,1)] void LoadMatcher(int3 p : SV_DispatchThreadID) {
  if (!inGrid(p.xy)) return;
  float4 m = MatcherIn.Load(int3(p.xy, 0));
  Ui[id(p.xy)] = float4(isfinite(m.x) ? m.x : 0.0, isfinite(m.y) ? m.y : 0.0, 0.0, 0.0);
}

// ---------- 1 both-ways check and block means (cells 2x2)
float okc(int2 c, bool back, out float2 v) { float4 a = Vec[slot*CWD*CHT + c.y*CWD + c.x]; v = back ? a.zw : a.xy; int2 q = int2(floor(float2(c) + .5 + v / 8.)); if (q.x < 0 || q.y < 0 || q.x >= CWD || q.y >= CHT) return 0; float4 b = Vec[slot*CWD*CHT + q.y*CWD + q.x]; float2 r = v + (back ? b.xy : b.zw); return length(r) <= 1. + .05*length(v) ? 1. : 0.; }
[numthreads(8,8,1)] void Means(int3 p : SV_DispatchThreadID) {
  if (!inGrid(p.xy)) return;
  if (!inb(p.xy)) { Bm[id(p.xy)] = 0; Bm[NB + id(p.xy)] = 0; return; }
  float2 v;
  [loop] for (int k = 0; k < 2; k++) { float2 s = 0; float n = 0; [loop] for (int i = 0; i < 4; i++) { float w = okc(p.xy*2 + int2(i&1, i>>1), k == 1, v); s += w*v; n += w; } Bm[k*NB + id(p.xy)] = float4((k ? -1. : 1.)*s / max(n, 1e-6), n / 4., n); }
}

// ---------- 2 robust local motion
[numthreads(8,8,1)] void Local(int3 p : SV_DispatchThreadID) {
  if (!inGrid(p.xy)) return;
  if (!inb(p.xy)) { Vl[slot*NB + id(p.xy)] = 0; return; }
  float4 m[9]; float2 c[36]; float k[36]; int i, j;
  [loop] for (i = 0; i < 9; i++) { int2 q = p.xy + int2((int)((uint)i%3u) - 1, (int)((uint)i/3u) - 1); bool ok = inb(q); m[i] = ok ? Bm[id(q)] : 0; [unroll] for (j = 0; j < 4; j++) { float2 v = 0; k[i*4+j] = ok ? okc(q*2 + int2(j&1, j>>1), false, v) : 0; c[i*4+j] = v; } }
  float best = INFV; float2 V = 0; [loop] for (i = 0; i < 9; i++) { float e = m[i].w > 0 ? 0 : 1e8; [loop] for (j = 0; j < 9; j++) e += m[j].w*min(length(m[i].xy - m[j].xy), 4.); if (e < best) { best = e; V = m[i].xy; } }
  float c2 = 1, sW = 0, s = 0, n = 0; [loop] for (i = 0; i < 36; i++) n += k[i];
  [loop] for (int it = 0; it < 3; it++) { float2 a = 0; sW = 0; s = 0; [loop] for (i = 0; i < 36; i++) { float r = length(c[i] - V), g = 1 + (r/c2)*(r/c2); g = k[i] / (g*g); sW += g; a += g*c[i]; s += g*r; } V = a / max(sW, 1e-6); s /= max(sW, 1e-6); c2 = clamp(1.5*s, .35, 1.); }
  Vl[slot*NB + id(p.xy)] = float4(V, sW > 1. ? n / 36. : 0., s);
}

// ---------- 3 solid test: follow over lag pairs, 17 compares, 16 samples each
float dif(Texture2D<float> t, float2 o, float2 d, float a[16]) { float s = 0; [unroll] for (int i = 0; i < 16; i++) { float2 q = o + float2(i%4, i/4)*2. + 1. + d*.5; s += (q.x < -.5 || q.y < -.5 || q.x > 959.5 || q.y > 539.5) ? 255. : min(abs(pic(t, q) - a[i]), 255.); } return s / 16.; }
[numthreads(8,8,1)] void Hold(int3 p : SV_DispatchThreadID) {
  if (!inGrid(p.xy)) return;
  if (!inb(p.xy)) { MH[id(p.xy)] = 0; MH[NB + id(p.xy)] = 0; return; }
  float2 x0 = ctr(p.xy), x = x0; bool ok = true; int i;
  int2 bLo = hasPicRect != 0 ? int2(picX0, picY0) : int2(0, 0);
  int2 bHi = hasPicRect != 0 ? int2(max(picX0, picX1 - 1), max(picY0, picY1 - 1)) : int2(BW - 1, BH - 1);
  float2 xMin = float2(picX0, picY0)*16. - .5*float2(W, H);
  float2 xMax = float2(picX1, picY1)*16. - .5*float2(W, H);
  [loop] for (i = 0; i < lag; i++) {
    int2 q = clamp(int2(floor((x + .5*float2(W,H)) / 16.)), bLo, bHi);
    float4 v = Vl[(int)((uint)(slot + 5 - lag + 1 + i) % 5u)*NB + id(q)];
    bool inside = hasPicRect != 0
      ? (x.x >= xMin.x && x.y >= xMin.y && x.x < xMax.x && x.y < xMax.y && inb(q))
      : (abs(x.x) < .5*W && abs(x.y) < .5*H && (useMask == 0 || inb(q)));
    ok = ok && v.z > .2 && inside;
    x += v.xy;
  }
  bool endInside = hasPicRect != 0
    ? (x.x > xMin.x + 12. && x.y > xMin.y + 12. && x.x < xMax.x - 12. && x.y < xMax.y - 12.)
    : (abs(x.x) < .5*W - 12 && abs(x.y) < .5*H - 12);
  ok = ok && endInside;
  float2 d = x - x0, o = float2(p.xy)*8.; float a[16]; [unroll] for (i = 0; i < 16; i++) a[i] = As.Load(int3(o + float2(i%4, i/4)*2 + 1, 0))*255.;
  float c = INFV, n = INFV, sd = INFV; [loop] for (i = 0; i < 9; i++) { float2 g = float2((int)((uint)i%3u) - 1, (int)((uint)i/3u) - 1); c = min(c, dif(Bs, o, d + g, a)); if (i != 4) { n = min(n, dif(Bs, o, d + 3*g, a)); sd = min(sd, dif(As, o, 2*g, a)); } }
  bool M = ok && sd >= .6; MH[id(p.xy)] = (M ? 1u : 0u) | ((M && c < .65*n) ? 2u : 0u); MH[NB + id(p.xy)] = 0;
}
[numthreads(8,8,1)] void Carry(int3 p : SV_DispatchThreadID) { if (!inb(p.xy)) return; int f = (P0i & 1)*NB, g = (1 - (P0i & 1))*NB; uint a = MH[f + id(p.xy)]; if (a) { float2 v = Vl[(int)((uint)(slot + 5 - lag + 1 + P0i) % 5u)*NB + id(p.xy)].xy; int2 q = p.xy + int2(round(v / 16.)); if (inb(q)) InterlockedOr(MH[g + id(q)], a); } }
[numthreads(8,8,1)] void Clear(int3 p : SV_DispatchThreadID) { if (inGrid(p.xy)) MH[(P0i & 1)*NB + id(p.xy)] = 0; }
[numthreads(8,8,1)] void Neigh(int3 p : SV_DispatchThreadID) {
  if (!inGrid(p.xy)) return;
  if (!inb(p.xy)) { S[id(p.xy)] = 0; return; }
  int f = ((lag - 1) & 1)*NB; uint a = MH[f + id(p.xy)]; float h = 0, m = 0;
  [loop] for (int i = 0; i < 25; i++) { int2 q = p.xy + int2((int)((uint)i%5u) - 2, (int)((uint)i/5u) - 2); if (inb(q)) { uint b = MH[f + id(q)]; m += b & 1; h += (b >> 1) & 1; } }
  S[id(p.xy)] = ((a & 1) && m >= 4 && h >= .4*m) ? 1 : 0;
}
[numthreads(8,8,1)] void Dense(int3 p : SV_DispatchThreadID) {
  if (!inGrid(p.xy)) return;
  int f = (P0i & 1)*NB, g = NB - f;
  if (!inb(p.xy)) { S[g + id(p.xy)] = 0; return; }
  float h = 0; [loop] for (int i = 0; i < 25; i++) { int2 q = p.xy + int2((int)((uint)i%5u) - 2, (int)((uint)i/5u) - 2); if (inb(q)) h += S[f + id(q)]; }
  S[g + id(p.xy)] = (S[f + id(p.xy)] > 0 && h >= 6) ? 1 : 0;
}
[numthreads(1,1,1)] void Rows(int3 p : SV_DispatchThreadID) {
  float a = 0, b = 0;
  [loop] for (int x = 0; x < BW; x++) {
    if (!inb(int2(x, p.y))) continue;
    float v = Vl[slot*NB + p.y*BW + x].z >= .3 ? 1 : 0;
    b += v;
    a += S[p.y*BW + x] > 0 ? v : 0;
  }
  S[2*NB + p.y] = a; S[2*NB + 70 + p.y] = b;
}
[numthreads(1,1,1)] void List(int3 p : SV_DispatchThreadID) {
  float n = 0, m = 0; int x;
  [loop] for (x = 0; x <= p.y; x++) { if (x < p.y) n += S[2*NB + x]; m += S[2*NB + 70 + x]; }
  int o = (int)n;
  [loop] for (x = 0; x < BW; x++)
    if (inb(int2(x, p.y)) && S[p.y*BW + x] > 0 && Vl[slot*NB + p.y*BW + x].z >= .3)
      S[2*NB + 140 + o++] = p.y*BW + x;
  if (p.y == BH - 1) { S[2*NB + 67] = o; S[2*NB + 68] = (o >= 100 && m >= 150) ? 1 : 0; S[2*NB + 69] = m; }
}

// ---------- 4 camera: 128 tries of two solid blocks, then weighted rounds
float rnd(int i, int k) { uint u = (uint)(i*2 + k + 1)*2654435761u; u ^= u >> 15; u *= 2246822519u; u ^= u >> 13; return (float)(u >> 8) / 16777216.; }
float sig(float4 v) { float a = .35*min(v.w, 5.), b = .004*length(v.xy); return sqrt(.0144 + a*a + b*b); }
groupshared float gs[64]; groupshared float4 gm;
int pick(float r) { return (int)S[2*NB + 140 + (int)floor(r*S[2*NB + 67])]; }
[numthreads(64,1,1)] void Tries(int3 g : SV_GroupID, int t : SV_GroupIndex) {
  if (t == 0) {
    if (S[2*NB + 68] > 0 && S[2*NB + 67] >= 1) {
      int i = pick(rnd(g.x, 0)), j = pick(rnd(g.x, 1));
      float2 pi_ = ctr(int2((int)((uint)i%(uint)BW), (int)((uint)i/(uint)BW))), pj = ctr(int2((int)((uint)j%(uint)BW), (int)((uint)j/(uint)BW))), z = pi_ - pj;
      float2 di = pi_ + Vl[slot*NB + i].xy, dj = pj + Vl[slot*NB + j].xy, q = di - dj;
      float n = dot(z, z); float2 a = float2(1, 0);
      if (n > .0025*W*W) a = float2(q.x*z.x + q.y*z.y, q.y*z.x - q.x*z.y) / n;
      if (length(a - float2(1, 0)) > .25) a = float2(1, 0);
      gm = float4(a, di - float2(a.x*pi_.x - a.y*pi_.y, a.y*pi_.x + a.x*pi_.y));
    } else {
      gm = float4(1, 0, 0, 0);
    }
  }
  GroupMemoryBarrierWithGroupSync(); float s = 0;
  [loop] for (int b = t*3; b < NB; b += 192) {
    int2 bp = int2((int)((uint)b%(uint)BW), (int)((uint)b/(uint)BW));
    if (!inb(bp)) continue;
    float4 v = Vl[slot*NB + b]; if (v.z < .3) continue;
    float2 x = ctr(bp), e = (g.x == 128 ? x + cam(40, x) : float2(gm.x*x.x - gm.y*x.y, gm.y*x.x + gm.x*x.y) + gm.zw) - x - v.xy;
    float k = sig(v); s += min(dot(e, e)/(k*k), 9.)*(S[b] > 0 ? 4. : 1.);
  }
  gs[t] = s; GroupMemoryBarrierWithGroupSync(); if (t == 0) { float u = 0; [loop] for (int i = 0; i < 64; i++) u += gs[i]; Tr[g.x*2] = gm; Tr[g.x*2 + 1] = u; }
}
[numthreads(1,1,1)] void Best() { float b = INFV; int k = 0; [loop] for (int i = 0; i < 128; i++) { float c = Tr[i*2 + 1].x; if (c < b) { b = c; k = i; } } float4 a = Tr[k*2]; float h[9] = { a.x, -a.y, a.z, a.y, a.x, a.w, 0, 0, 1 }; bool pv = hasPrev > 0 && Hs[49] > 0 && Tr[257].x < 1.05*b; [loop] for (int j = 0; j < 9; j++) Hs[j] = pv ? Hs[40 + j] : h[j]; }
groupshared float gp[64][46];
// block rounds: normal equations of 8 (or 4) numbers, normalised by half the width
[numthreads(8,8,1)] void FitSum(int3 g : SV_GroupID, int3 p : SV_DispatchThreadID, int t : SV_GroupIndex) {
  float J[8], K_[8]; float2 y = 0; float w = 0; float sc = .5*W; int i, j, n = 0; [unroll] for (i = 0; i < 8; i++) { J[i] = 0; K_[i] = 0; }
  if (inb(p.xy)) { float4 v = Vl[slot*NB + id(p.xy)]; if (v.z >= .3) { float2 x = ctr(p.xy), e = cam(0, x) - v.xy; float k = sig(v), r = length(e)/k, c = max(2., 5. - .6*P0i); w = (S[id(p.xy)] > 0 ? 4. : 1.)/(k*k); float q = 1 + (r/c)*(r/c); w /= q*q; x /= sc; y = v.xy/sc; float2 z = x + y; J[0] = x.x; J[1] = x.y; J[2] = 1; J[6] = -x.x*z.x; J[7] = -x.y*z.x; K_[3] = x.x; K_[4] = x.y; K_[5] = 1; K_[6] = -x.x*z.y; K_[7] = -x.y*z.y; } }
  [loop] for (i = 0; i < 8; i++) [loop] for (j = i; j < 8; j++) gp[t][n++] = w*(J[i]*J[j] + K_[i]*K_[j]); [loop] for (i = 0; i < 8; i++) gp[t][36 + i] = w*(J[i]*y.x + K_[i]*y.y);
  GroupMemoryBarrierWithGroupSync(); if (t < 44) { float s = 0; [loop] for (i = 0; i < 64; i++) s += gp[i][t]; Ps[(g.y*15 + g.x)*64 + t] = s; }
}
// M-26: Unpivoted Gaussian elimination is preserved verbatim from card.hlsl for S20/skil0 bit-exactness (P0_3).
// Degenerate pivots (|M[i][i]| <= 1e-30) zero their row; Check() rejects any resulting singular/non-finite H via detH.
// Tries() also clamps candidate scale/roll to +/-25% (0.75..1.25), falling back to identity beyond that range.
void solve(inout float M[9][10], int n) {
  [loop] for (int i = 0; i < 9; i++) {
    if (i < n) {
      if (!(abs(M[i][i]) > 1e-30) || !isfinite(M[i][i])) { [loop] for (int k = 0; k < 10; k++) M[i][k] = 0; continue; }
      float d = 1/M[i][i];
      [loop] for (int j = 0; j < 9; j++) { if (j != i && j < n) { float f = M[j][i]*d; [loop] for (int k = 0; k < 10; k++) M[j][k] -= f*M[i][k]; } }
    }
  }
  [loop] for (int q = 0; q < 9; q++) if (q < n) M[q][9] = (abs(M[q][q]) > 1e-30 && isfinite(M[q][q])) ? (M[q][9] / M[q][q]) : 0;
}
[numthreads(1,1,1)] void FitSolve() {
  float a[44]; int i, j, n = 0; [loop] for (i = 0; i < 44; i++) a[i] = Ps[2040*64 + i]; float M[9][10]; [loop] for (i = 0; i < 9; i++) [loop] for (j = 0; j < 10; j++) M[i][j] = 0; [loop] for (i = 0; i < 8; i++) [loop] for (j = i; j < 8; j++) { M[i][j] = a[n]; M[j][i] = a[n]; n++; } [loop] for (i = 0; i < 8; i++) M[i][9] = a[36 + i];
  float sc = .5*W; float h[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
  if (P0i < 2) { float Q[9][10]; [loop] for (i = 0; i < 9; i++) [loop] for (j = 0; j < 10; j++) Q[i][j] = 0; int r[4][2] = { {0,4},{3,1},{2,8},{5,8} }; float s1[4][2] = { {1,1},{1,-1},{1,0},{1,0} }; [loop] for (i = 0; i < 4; i++) { [loop] for (j = 0; j < 4; j++) { float v = 0; [loop] for (int k = 0; k < 4; k++) v += s1[i][k&1]*s1[j][k>>1]*M[r[i][k&1]][r[j][k>>1]]; Q[i][j] = v; } Q[i][9] = s1[i][0]*M[r[i][0]][9] + s1[i][1]*M[r[i][1]][9]; } [loop] for (i = 0; i < 4; i++) Q[i][i] *= 1 + 1e-6; solve(Q, 4); h[0] = 1 + Q[0][9]; h[1] = -Q[1][9]; h[2] = Q[2][9]*sc; h[3] = Q[1][9]; h[4] = 1 + Q[0][9]; h[5] = Q[3][9]*sc; }
  else { [loop] for (i = 0; i < 8; i++) M[i][i] *= 1 + 1e-6; solve(M, 8); h[0] = 1 + M[0][9]; h[1] = M[1][9]; h[2] = M[2][9]*sc; h[3] = M[3][9]; h[4] = 1 + M[4][9]; h[5] = M[5][9]*sc; h[6] = M[6][9]/sc; h[7] = M[7][9]/sc; }
  [loop] for (i = 0; i < 9; i++) { Hs[i] = h[i]; Hs[20 + i] = h[i]; } Hs[30] = 0; Hs[31] = 6; Hs[9] = INFV;
}

// ---------- 5 sharpen on the half picture: every 4th sample of the blocks near the camera, 9 numbers
[numthreads(8,8,1)] void Use(int3 p : SV_DispatchThreadID) {
  if (!inGrid(p.xy)) return;
  if (!inb(p.xy)) { S[NB + id(p.xy)] = 0; return; }
  float4 v = Vl[slot*NB + id(p.xy)];
  S[NB + id(p.xy)] = (v.z >= .3 && length(cam(0, ctr(p.xy)) - v.xy) <= max(.6, min(1.5*v.w, 1.))) ? 1 : 0;
}
[numthreads(8,8,1)] void ShSum(int3 g : SV_GroupID, int3 p : SV_DispatchThreadID, int t : SV_GroupIndex) {
  int i, j, n = 0; float J[9]; [unroll] for (i = 0; i < 9; i++) J[i] = 0; float w = 0, r = 0, c = 0, cn = 0; int2 q = p.xy*4 + 2, b = int2((uint2)q >> 3u);
  if (inb(b) && S[NB + id(b)] > 0) { float sc = .5*W; float2 X = float2(2*q.x + 1 - .5*W, 2*q.y + 1 - .5*H), m = (X + cam(20, X) + .5*float2(W, H) - 1)*.5; if (m.x > 1 && m.y > 1 && m.x < 958 && m.y < 538) { r = pic(B, m) - A.Load(int3(q, 0))*255. - Hs[30]; float s2 = 2*Hs[31], e = 1 + (r/s2)*(r/s2); w = 1/(e*e); c = min(abs(r), 20.); cn = 1; float2 gd = GB.SampleLevel(L0, (m + .5)/float2(960, 540), 0)*sc*.5; float2 x = X/sc; float3 z = float3(Hs[20]*x.x + Hs[21]*x.y + Hs[22]/sc, Hs[23]*x.x + Hs[24]*x.y + Hs[25]/sc, Hs[26]*sc*x.x + Hs[27]*sc*x.y + Hs[28]); if (abs(z.z) > 1e-6 && isfinite(z.z)) { float d = 1/z.z, u = z.x*d, v = z.y*d, k = -(gd.x*u + gd.y*v); J[0] = gd.x*x.x*d; J[1] = gd.x*x.y*d; J[2] = gd.x*d; J[3] = gd.y*x.x*d; J[4] = gd.y*x.y*d; J[5] = gd.y*d; J[6] = k*x.x*d; J[7] = k*x.y*d; J[8] = -1; bool jOk = true; [unroll] for (i = 0; i < 9; i++) if (!isfinite(J[i])) jOk = false; if (!jOk) { [unroll] for (i = 0; i < 9; i++) J[i] = 0; w = 0; c = 0; cn = 0; } } else { w = 0; c = 0; cn = 0; } } }
  [loop] for (i = 0; i < 9; i++) [loop] for (j = i; j < 9; j++) gp[t][n++] = w*J[i]*J[j]; gp[t][45] = c; GroupMemoryBarrierWithGroupSync(); if (t < 46) { float s = 0; [loop] for (i = 0; i < 64; i++) s += gp[i][t]; Ps[(g.y*30 + g.x)*64 + t] = s; } GroupMemoryBarrierWithGroupSync();
  [unroll] for (i = 0; i < 9; i++) gp[t][i] = w*J[i]*r; gp[t][9] = cn; gp[t][10] = w*abs(r); gp[t][11] = w; GroupMemoryBarrierWithGroupSync(); if (t < 12) { float s = 0; [loop] for (i = 0; i < 64; i++) s += gp[i][t]; Ps[(g.y*30 + g.x)*64 + 46 + t] = s; }
}
[numthreads(64,1,1)] void Red(int3 g : SV_GroupID, int t : SV_GroupIndex) { float s = 0; [loop] for (int j = 0; j < P0i; j++) s += Ps[(P1i + g.y*P0i + j)*64 + t]; Ps[(P1i ? 2040 : 2048 + g.y)*64 + t] = s; }
[numthreads(1,1,1)] void ShSolve() {
  int i, j, n = 0, o = 2040*64; if (!(Ps[o + 55] >= 400)) return; float c = Ps[o + 45]/max(Ps[o + 55], 1);
  if (c < Hs[9] && abs(Hs[28]) > 1e-30 && isfinite(Hs[28])) { Hs[9] = c; [loop] for (i = 0; i < 9; i++) Hs[i] = Hs[20 + i]/Hs[28]; }
  if (P1i) return;
  float M[9][10]; [loop] for (i = 0; i < 9; i++) [loop] for (j = i; j < 9; j++) { M[i][j] = Ps[o + n]; M[j][i] = Ps[o + n]; n++; } [loop] for (i = 0; i < 9; i++) { M[i][9] = Ps[o + 46 + i]; M[i][i] = M[i][i]*1.001 + 1e-9; } solve(M, 9); float sc = .5*W; float newS = 1.25*Ps[o + 56]/max(Ps[o + 57], 1); if (isfinite(newS)) Hs[31] = max(newS, .5); float newOff = Hs[30] - M[8][9]; if (isfinite(newOff)) Hs[30] = newOff;
  float G[9] = { Hs[20], Hs[21], Hs[22]/sc, Hs[23], Hs[24], Hs[25]/sc, Hs[26]*sc, Hs[27]*sc, Hs[28] }; [loop] for (i = 0; i < 8; i++) G[i] -= M[i][9];
  bool gOk = (abs(G[8]) > 1e-6); [unroll] for (i = 0; i < 9; i++) if (!isfinite(G[i])) gOk = false; if (gOk) { float k = 1/G[8]; float H2[8] = { G[0]*k, G[1]*k, G[2]*k*sc, G[3]*k, G[4]*k, G[5]*k*sc, G[6]*k/sc, G[7]*k/sc }; bool hOk = true; [unroll] for (i = 0; i < 8; i++) if (!isfinite(H2[i])) hOk = false; if (hOk) { [unroll] for (i = 0; i < 8; i++) Hs[20 + i] = H2[i]; Hs[28] = 1; } }
}

// ---------- [NEW] Check: validate finite camera & inverse after Step 5 (never overwrites previous Hs[40..49] before Meas)
[numthreads(1,1,1)] void Check() {
  SummaryOut.Store3(0, uint3(0, 0, 0));
  bool ok = (silentOut == 0) && (S[2*NB + 68] > 0.0);
  int i;
  float h[9];
  [loop] for (i = 0; i < 9; i++) {
    h[i] = Hs[i];
    if (!isfinite(h[i])) ok = false;
  }
  if (isfinite(h[8]) && abs(h[8]) > 1e-30) {
    float invK = 1.0 / h[8];
    [loop] for (i = 0; i < 9; i++) {
      h[i] *= invK;
      if (!isfinite(h[i])) ok = false;
    }
    h[8] = 1.0;
  } else {
    ok = false;
  }
  float a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7], k = h[8];
  float m[9] = { e*k - f*hh, c*hh - b*k, b*f - c*e, f*g - d*k, a*k - c*g, c*d - a*f, d*hh - e*g, b*g - a*hh, a*e - b*d };
  // M-08: reject singular/rank-deficient 3x3 homographies using the exact cofactor determinant.
  // Valid homographies with h[8]=1 and scale within +/-25% satisfy |detH| >= 0.56 >> 1e-12 (Rule-1 singularity guard).
  float detH = a*m[0] + b*m[3] + c*m[6];
  if (!(abs(detH) > 1e-12) || !isfinite(detH)) ok = false;
  if (!(abs(m[8]) > 1e-12) || !isfinite(m[8])) ok = false;
  float invH[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
  if (ok) {
    [loop] for (i = 0; i < 9; i++) {
      invH[i] = m[i] / m[8];
      if (!isfinite(invH[i])) ok = false;
    }
  }
  if (ok) {
    float2 corners[5] = { float2(0, 0), float2(-.5*W, -.5*H), float2(.5*W, -.5*H), float2(-.5*W, .5*H), float2(.5*W, .5*H) };
    [loop] for (i = 0; i < 5; i++) {
      float wf = h[6]*corners[i].x + h[7]*corners[i].y + h[8];
      float wb = invH[6]*corners[i].x + invH[7]*corners[i].y + invH[8];
      if (!(abs(wf) > 1e-6) || !(abs(wb) > 1e-6) || !isfinite(wf) || !isfinite(wb)) ok = false;
    }
  }
  if (ok) {
    [loop] for (i = 0; i < 9; i++) { Hs[i] = h[i]; Hs[50 + i] = invH[i]; }
    Hs[124] = 1.0;
    Hs[125] = isfinite(S[2*NB + 69]) ? S[2*NB + 69] : 0.0;
    Hs[126] = isfinite(S[2*NB + 67]) ? S[2*NB + 67] : 0.0;
  } else {
    float idm[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    [loop] for (i = 0; i < 9; i++) { Hs[i] = idm[i]; Hs[20 + i] = idm[i]; Hs[50 + i] = idm[i]; }
    S[2*NB + 68] = 0.0;
    Hs[64] = 0.0; Hs[65] = 0.0; Hs[66] = 0.0;
    Hs[124] = 0.0; Hs[125] = 0.0; Hs[126] = 0.0;
  }
}

// ---------- 6 structure numbers and costs: 6x6 samples over 12x12 half samples
[numthreads(8,8,1)] void Struct(int3 p : SV_DispatchThreadID) { if (!inb(p.xy)) return; float3 s = 0; [loop] for (int i = 0; i < 144; i++) { int2 ij = int2((int)((uint)i%12u), (int)((uint)i/12u)); float2 g = GA.Load(int3(clamp(p.xy*8 - 2 + ij, 0, int2(959, 539)), 0)); int2 k = min(ij, 11 - ij); float w = min(k.x + 1, 5)*min(k.y + 1, 5); s += w*float3(g.x*g.x, g.x*g.y, g.y*g.y); } Gs[id(p.xy)] = float4(s/1600., 0); }
float cost(int2 b, float2 v) { float s = 0; [loop] for (int i = 0; i < 36; i++) { float2 q = float2(b*8 - 2) + float2((int)((uint)i%6u), (int)((uint)i/6u))*2 + .5; s += abs(pic(A, q) - pic(B, q + v*.5)); } return s/36.; }
[numthreads(8,8,1)] void Costs(int3 p : SV_DispatchThreadID) { if (!inb(p.xy)) return; int b = id(p.xy); Co[b] = float4(cost(p.xy, Ui[b].xy), cost(p.xy, Bm[b].xy), 0, 0); }

// ---------- 7 one measurement per block: matcher, NVIDIA mean, pair before (its backward vectors sit on this picture)
float3 info(float3 g, float c, float q) { float k = KN/4/((KC*c)*(KC*c) + KSN*KSN); float3 a = inv(float3(g.x*k + 1e-4, g.y*k, g.z*k + 1e-4)); return inv(float3(a.x + q*q, a.y, a.z + q*q)); }
[numthreads(8,8,1)] void Meas(int3 p : SV_DispatchThreadID) {
  if (!inb(p.xy)) return;
  int b = id(p.xy); float2 x = ctr(p.xy), C = cam(0, x); float3 g = Gs[b].xyz; float4 co = Co[b], f = Bm[b]; float2 r = Ui[b].xy - C;
  float3 J = info(g, co.x, chain > 0 ? KQG : KQ), F = info(g, co.y, KQF)*f.z; float2 m = mv(J, r) + mv(F, f.xy - C); J += F; float2 R = mv(inv(J), m);
  if (hasPrev > 0 && Hs[49] > 0 && useP > 0) { float4 q = Rg[4*NB + b]; float2 pr = q.xy; float qp = QP*QP + QPR*QPR*dot(pr, pr); float3 y = inv(info(g, co.y, KQF)); y = inv(float3(y.x + qp, y.y, y.z + qp))*q.z; m = mv(J, R) + mv(y, pr); J += y; R = mv(inv(J), m); }
  float3 Q = inv(J); JR[2*b] = float4(J, Q.x + Q.z); JR[2*b + 1] = float4(R, 0, 0); Pi[3*b + 2] = float4(1, 0, 0, 0);
}
[numthreads(8,8,1)] void Past(int3 p : SV_DispatchThreadID) {
  if (!inGrid(p.xy)) return;
  int b = id(p.xy);
  if (!inb(p.xy) || silentOut != 0 || !(Hs[49] > 0.0)) { Rg[4*NB + b] = float4(0, 0, 0, 0); return; }
  float4 q = Bm[NB + b];
  float2 rv = q.xy + cam(50, ctr(p.xy));
  Rg[4*NB + b] = (isfinite(rv.x) && isfinite(rv.y) && isfinite(q.z)) ? float4(rv, q.z, 0) : float4(0, 0, 0, 0);
}

// ---------- 8 four levels: sums over 1, 3x3, 9x9, 27x27 blocks
[numthreads(8,8,1)] void Lev0(int3 p : SV_DispatchThreadID) { if (!inb(p.xy)) return; int b = id(p.xy); float w = Pi[3*b + 2].x; float3 J = JR[2*b].xyz; float2 R = JR[2*b + 1].xy; float s1 = S1*S1, qs = JR[2*b].w; float3 Q = inv(J); bool good = qs < MQ*MQ; float in_ = good ? min(1/(qs + .02), 25.) : 0; float on = qf(inv(Q + float3(s1, 0, s1)), R) <= CHI1 ? in_ : 0; T[2*b] = float4(J*w, on); T[2*b + 1] = float4(mv(J, R)*w, in_, good ? 1 : 0); }
[numthreads(8,8,1)] void Lev(int3 p : SV_DispatchThreadID) { if (!inb(p.xy)) return; int b = id(p.xy), l = P0i, d = P1i; float4 u = 0, v = 0; [loop] for (int i = 0; i < 9; i++) { int2 q = p.xy + int2((int)((uint)i%3u) - 1, (int)((uint)i/3u) - 1)*d; if (inb(q)) { int k = ((l - 1)*NB + id(q))*2; u += T[k]; v += T[k + 1]; } } T[(l*NB + b)*2] = u; T[(l*NB + b)*2 + 1] = v; }
static const int2 D8[8] = { int2(-1,-1), int2(0,-1), int2(1,-1), int2(-1,0), int2(1,0), int2(-1,1), int2(0,1), int2(1,1) };
[numthreads(8,8,1)] void Ring(int3 p : SV_DispatchThreadID) {
  if (!inb(p.xy)) return; int b = id(p.xy), k = P0i, d = P1i, i; float4 t[8]; float2 y[8]; float tr[8];
  [loop] for (i = 0; i < 8; i++) { int2 q = p.xy + D8[i]*d; bool ok = inb(q); int o = (k*NB + (ok ? id(q) : 0))*2; t[i] = ok ? T[o] : 0; y[i] = ok ? T[o + 1].xy : 0; tr[i] = t[i].x + t[i].z + 1e-9; }
  float3 Asum = float3(1e-6, 0, 1e-6); float2 m = 0; [loop] for (i = 0; i < 8; i++) { float f = min(tr[i], tr[7 - i])/tr[i]; f = f + (1 - f)*ETA; t[i].xyz *= f; y[i] *= f; Asum += t[i].xyz; m += y[i]; } float3 Ai = inv(Asum); m = mv(Ai, m);
  float sw = 0, t2 = 0; [loop] for (i = 0; i < 8; i++) { float3 a = inv(t[i].xyz + float3(1e-6, 0, 1e-6)); float2 e = mv(a, y[i]) - m; float cv = .5*(a.x + a.z), w = 1/(cv + .05); sw += w; t2 += w*min(max(.5*dot(e, e) - cv, 0), 25.); }
  Rg[(k*NB + b)] = float4(m, t2/max(sw, 1e-9), Ai.x + Ai.z); Pi[(NB*(k + 1) + b)*3] = float4(Ai, 0);
}
groupshared float g6[64][6];
[numthreads(8,8,1)] void Glob(int3 g : SV_GroupID, int3 p : SV_DispatchThreadID, int t : SV_GroupIndex) {
  int i; [unroll] for (i = 0; i < 6; i++) g6[t][i] = 0;
  if (inb(p.xy)) {
    int b = id(p.xy); float4 J = JR[2*b]; float2 R = JR[2*b + 1].xy; float trj = min(J.x + J.z, 50.);
    if (P0i == 0) { float4 a = Rg[P1i*NB + b]; float3 Ai = Pi[(NB*(P1i + 1) + b)*3].xyz; float2 e = R - a.xy; float gd = min(.5*dot(e, e), CAPV*CAPV); float3 q = inv(Ai); float w = trj*min(q.x + q.z, 50.); g6[t][0] = w*max(gd - .5*a.w - .5*J.w, 0); g6[t][1] = w; }
    if (P0i == 1) { float r = max(min(.5*dot(R, R), CAPV*CAPV) - .5*J.w, 0); float w = P1i ? Pi[3*b + 2].x*0 + trj : trj; g6[t][0] = w*r; g6[t][1] = w; g6[t][2] = T[2*b].w; g6[t][3] = T[2*b + 1].z; }
    if (P0i == 2) { float4 q = T[(NB*4 + b)*2]; g6[t][0] = q.x; g6[t][1] = q.y; }
  }
  GroupMemoryBarrierWithGroupSync(); if (t < 6) { float s = 0; [loop] for (i = 0; i < 64; i++) s += g6[i][t]; Ps[(g.y*15 + g.x)*64 + t] = s; }
}
[numthreads(1,1,1)] void GlobEnd() {
  float s[6]; int i; [loop] for (i = 0; i < 6; i++) s[i] = Ps[2040*64 + i];
  if (P0i == 0) Hs[60 + P1i] = s[0]/max(s[1], 1e-6);
  if (P0i == 1) { Hs[64] = S00*S00 + S0K*s[0]/max(s[1], 1e-6); Hs[65] = (s[2] + 5*PRI)/(s[3] + 5); }
  if (P0i == 2) Hs[66] = (s[0] + 5)/(s[1] + 5);
}
[numthreads(8,8,1)] void Prior(int3 p : SV_DispatchThreadID) {
  if (!inb(p.xy)) return; int b = id(p.xy); float a = (Hs[64] > 0.0 && isfinite(Hs[64])) ? (1/Hs[64]) : 0.0; float3 I = float3(a, 0, a); float2 mu = 0;
  [loop] for (int k = 3; k >= 0; k--) { float4 r = Rg[k*NB + b]; float3 Ai = Pi[(NB*(k + 1) + b)*3].xyz; float v = KAP*r.z + NU*NU*(k + 1) + GLOB*Hs[60 + k]; float3 Ik = inv(Ai + float3(v, 0, v)); float x = .5*qf(inv(inv(Ik + float3(1e-6, 0, 1e-6)) + inv(I)), r.xy - mu); if (!isfinite(x)) x = 1.0; I /= pow(max(x, 1), SEQ); float3 N = I + Ik; mu = mv(inv(N), mv(I, mu) + mv(Ik, r.xy)); I = N; }
  float3 co = inv(I); float4 J = JR[2*b]; float3 Q = inv(J.xyz); float2 R = JR[2*b + 1].xy; float chi = qf(inv(Q + co), R - mu), w = 1 + chi/OWN; Pi[3*b + 2] = float4(1/(w*w), chi, 0, 0); Pi[3*b] = float4(co, 0); Pi[3*b + 1] = float4(mu, 0, 0); bool good = J.w < MQ*MQ; float in_ = good ? min(1/(J.w + .02), 25.) : 0; T[(NB*4 + b)*2] = float4(min(.5*chi, CCAP)*in_, in_, 0, 0);
}

// ---------- 9 the answer: rings or camera plane, whichever has the smaller expected error; picture has the last word
[numthreads(8,8,1)] void Final(int3 p : SV_DispatchThreadID) {
  if (!inb(p.xy)) return; int b = id(p.xy), i, k; float4 J = JR[2*b]; float2 R = JR[2*b + 1].xy; float3 co = Pi[3*b].xyz, Q = inv(J.xyz); float2 mu = Pi[3*b + 1].xy;
  float sx = 0, sn = 0; [loop] for (i = 0; i < 49; i++) { int2 q = p.xy + int2((int)((uint)i%7u) - 3, (int)((uint)i/7u) - 3); if (inb(q)) { float4 z = T[(NB*4 + id(q))*2]; sx += z.x; sn += z.y; } }
  float kl = max((sx + CN*25*Hs[66])/(sn + CN*25), 1.); co *= kl; float3 I = inv(co); float3 Y = J.xyz + I, po = inv(Y); float2 jr = mv(J.xyz, R), o = mv(po, jr + mv(I, mu)); float sd2 = po.x + po.z;
  float3 Jp = float3(1e-4, 0, 1e-4); float2 rp = 0; [loop] for (i = 0; i < 9; i++) { int2 q = p.xy + int2((int)((uint)i%3u) - 1, (int)((uint)i/3u) - 1); if (inb(q)) { float3 j = JR[2*id(q)].xyz; Jp += j/CJ; rp += mv(j, JR[2*id(q) + 1].xy)/CJ; } }
  float s1 = S1*S1; float3 c1 = Q + float3(s1, 0, s1), c2 = Q + co; float q1 = qf(inv(c1), R), x2 = qf(inv(c2), R - mu), a = Hs[65]*PN, bb = PN, be = 1, lim = PM4; int lv = 9; float3 Qp = inv(Jp);
  if (J.w >= MQ*MQ) q1 = max(q1, qf(inv(Qp + float3(s1, 0, s1)), mv(Qp, rp)));
  [loop] for (k = 0; k < 4; k++) { int d = k == 0 ? 1 : k == 1 ? 3 : k == 2 ? 9 : 27; float cnt = 0; [loop] for (i = 0; i < 8; i++) { int2 q = p.xy + D8[i]*d; if (inb(q)) { int t = (k*NB + id(q))*2; float n = T[t + 1].z, f = T[t].w/max(n, 1e-6), c = min(n, CSAT); a += be*c*f; bb += be*c; cnt += T[t + 1].w >= max(1, (int)((uint)d/3u)) ? 1 : 0; } } be *= BETA; if (cnt >= 3 && lv > 4) lv = k; }
  lim = J.w < MQ*MQ ? PMO : lv == 0 ? PM0 : lv == 1 ? PM1 : lv == 2 ? PM2 : lv == 3 ? PM3 : PM4;
  float pp = clamp(pow(max(a/max(bb, 1e-6), 1e-6), PGAM), .01, .99), l1 = pp*exp(-.5*min(q1, 60))/sqrt(det(c1)), l2 = (1 - pp)*exp(-.5*min(x2, 60))/sqrt(det(c2)), p1 = l1/max(l1 + l2, 1e-30);
  float3 v1 = inv(J.xyz + float3(1/s1, 0, 1/s1)); float2 o1 = mv(v1, jr); float dd = dot(o1 - o, o1 - o), e1 = v1.x + v1.z + (1 - p1)*(dd + sd2), e2 = sd2 + p1*dd;
  bool pl = e1 < e2; if (pl) o = o1; if (pl && J.w >= MQ*MQ) lim = max(lim, PMH*saturate((Hs[65] - PG0)/(PG1 - PG0)));
  float rawE = pl ? e1 : e2; float sd = isfinite(rawE) ? sqrt(max(rawE, 0.0)) : 9.0; float2 v = cam(0, ctr(p.xy)) + o; float c = cost(p.xy, v);
  bool take = S[2*NB + 68] > 0 && c <= Co[b].x*(1 + VA) + VB && sd <= lim;
  Out[b] = float4(take ? v : Ui[b].xy, sd, (take ? 1 : 0) + (pl ? 2 : 0));
}
[numthreads(8,8,1)] void Through(int3 p : SV_DispatchThreadID) {
  if (inGrid(p.xy)) Out[id(p.xy)] = float4(Ui[id(p.xy)].xy, 9, 0);
  if (p.x + p.y == 0) { Hs[49] = 0; Hs[124] = 0; }
}
[numthreads(1,1,1)] void EndPair() {
  int i;
  bool ok = (silentOut == 0) && (Hs[124] > 0.0) && (S[2*NB + 68] > 0.0);
  Hs[49] = ok ? 1.0 : 0.0;
  Hs[126] = ok ? S[2*NB + 67] : 0.0;
  if (ok) {
    [loop] for (i = 0; i < 9; i++) Hs[40 + i] = Hs[i];
  } else {
    float idm[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    [loop] for (i = 0; i < 9; i++) { Hs[i] = idm[i]; Hs[40 + i] = idm[i]; Hs[50 + i] = idm[i]; }
    Hs[64] = 0.0; Hs[65] = 0.0; Hs[66] = 0.0; Hs[125] = 0.0;
  }
}

// ---------- [NEW] Write: corrected vectors into 120x68 field (row 68 untouched), aux error + marks (1|2|4|8), and summary sums
[numthreads(8,8,1)] void Write(int3 p : SV_DispatchThreadID) {
  if (p.x >= BW || p.y >= (BH + 1)) return;
  float4 orig = MatcherIn.Load(int3(p.xy, 0));
  if (p.y >= BH || !inb(p.xy)) {
    FieldOut[p.xy] = orig;
    AuxOut[p.xy] = float4(9.0, 0.0, 0.0, 0.0);
    return;
  }
  SummaryOut.InterlockedAdd(0u, 1u);
  if (silentOut != 0 || !(Hs[124] > 0.0) || P0i == 0) {
    FieldOut[p.xy] = orig;
    AuxOut[p.xy] = float4(9.0, 0.0, 0.0, 0.0);
    return;
  }
  int b = id(p.xy);
  float4 o = Out[b];
  bool fin = isfinite(o.x) && isfinite(o.y) && isfinite(o.z) && isfinite(o.w);
  uint rawFlags = fin ? (uint)round(o.w) : 0u;
  bool known = fin && ((rawFlags & 1u) != 0u);
  bool planeBetter = fin && ((rawFlags & 2u) != 0u);
  float err = (fin && o.z >= 0.0) ? o.z : 9.0;
  uint marks = (known ? 1u : 0u) | (planeBetter ? 2u : 0u);
  if (known && err <= 0.3) marks |= 4u;
  float2 camV = cam(0, ctr(p.xy));
  bool onPlane = known && isfinite(camV.x) && isfinite(camV.y) && length(o.xy - camV) <= 1.0;
  if (onPlane) marks |= 8u;
  float4 outF = orig;
  if (known) {
    outF.xy = o.xy;
    if (trustMode == 1 && err <= 0.2) outF.z = 1.0;
    else if (trustMode == 2 && err <= 0.3) outF.z = 1.0;
    else if (trustMode == 3) outF.z = 1.0;
    SummaryOut.InterlockedAdd(4u, 1u);
  }
  if (onPlane) {
    SummaryOut.InterlockedAdd(8u, 1u);
  }
  FieldOut[p.xy] = outF;
  AuxOut[p.xy] = float4(err, (float)marks, 0.0, 0.0);
}

// ---------- pictures: soft copy for the solid test, slopes
[numthreads(8,8,1)] void BlurX(int3 p : SV_DispatchThreadID) { if (p.x >= 960 || p.y >= 540) return; static const float w[4] = { .5698, .2054, .0096, 0 }; float s = 0; [unroll] for (int i = -2; i <= 2; i++) s += w[abs(i)]*Src.Load(int3(clamp(p.x + i, 0, 959), p.y, 0)); Dst[p.xy] = s; }
[numthreads(8,8,1)] void BlurY(int3 p : SV_DispatchThreadID) { if (p.x >= 960 || p.y >= 540) return; static const float w[4] = { .5698, .2054, .0096, 0 }; float s = 0; [unroll] for (int i = -2; i <= 2; i++) s += w[abs(i)]*Src.Load(int3(p.x, clamp(p.y + i, 0, 539), 0)); Dst[p.xy] = s; }
[numthreads(8,8,1)] void Slope(int3 p : SV_DispatchThreadID) { if (p.x >= 960 || p.y >= 540) return; float v[9]; [unroll] for (int i = 0; i < 9; i++) v[i] = Src.Load(int3(clamp(p.xy + int2(i%3 - 1, i/3 - 1), 0, int2(959, 539)), 0))*255.; Dg[p.xy] = float2(3*(v[2] - v[0]) + 10*(v[5] - v[3]) + 3*(v[8] - v[6]), 3*(v[6] - v[0]) + 10*(v[7] - v[1]) + 3*(v[8] - v[2]))/32.; }
