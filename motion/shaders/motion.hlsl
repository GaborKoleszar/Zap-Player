// Motion-compensated frame interpolation on the GPU. Integer arithmetic throughout so the result
// matches reference.cpp bit for bit. Compiled at build time by fxc, one entry point per shader.
#include "vp/motion/params.h"

cbuffer Params : register(b0) {
    int W, H;      // picture size
    int PW, PH;    // padded to whole blocks
    int BW, BH;    // blocks
    int CW, CH;    // coarse (1/4) size of the padded picture
    int T;         // phase 0..256
    int MePass;    // 1 or 2; for cs_hist: 0 = coarse vectors, 1 = a field
    int Slot;      // cs_argmax: where the result goes; cs_me pass 2: 1 = count scene-cut blocks
    int HasOverlay;
};

#define CN (2 * MC_COARSE_RANGE + 1)
#define CSPAN (MC_COARSE_WIN + 2 * MC_COARSE_RANGE)
#define HSIDE (2 * MC_HIST_RANGE + 1)

uint4 rgba8(Texture2D<float4> t, int2 p) {
    return (uint4)(t.Load(int3(clamp(p.x, 0, W - 1), clamp(p.y, 0, H - 1), 0)) * 255.0 + 0.5);
}

// ------------------------------------------------------------------ luma of the padded picture
Texture2D<float4> LumaSrc : register(t0);
RWTexture2D<uint> LumaOut : register(u0);

[numthreads(8, 8, 1)]
void cs_luma(uint3 id : SV_DispatchThreadID) {
    if ((int)id.x >= PW || (int)id.y >= PH) return;
    uint4 c = rgba8(LumaSrc, int2(id.xy));
    LumaOut[id.xy] = (77 * c.r + 150 * c.g + 29 * c.b + 128) >> 8;
}

// ------------------------------------------------------------------ 1/4 downsample
Texture2D<uint> DsSrc : register(t0);
RWTexture2D<uint> DsOut : register(u0);

[numthreads(8, 8, 1)]
void cs_down(uint3 id : SV_DispatchThreadID) {
    if ((int)id.x >= CW || (int)id.y >= CH) return;
    uint s = 0;
    [unroll] for (int j = 0; j < 4; j++)
        [unroll] for (int i = 0; i < 4; i++) s += DsSrc.Load(int3(id.x * 4 + i, id.y * 4 + j, 0));
    DsOut[id.xy] = (s + 8) >> 4;
}

// ------------------------------------------------------------------ coarse full search
Texture2D<uint> CXc : register(t0);
Texture2D<uint> CYc : register(t1);
RWStructuredBuffer<int2> CoarseOut : register(u0);

groupshared uint gcBest;
groupshared uint gcX[MC_COARSE_WIN * MC_COARSE_WIN];
groupshared uint gcY[CSPAN * CSPAN];

[numthreads(64, 1, 1)]
void cs_coarse(uint3 gid : SV_GroupID, uint ti : SV_GroupIndex) {
    int x0 = clamp((int)gid.x * 4 - 2, 0, CW - MC_COARSE_WIN), y0 = clamp((int)gid.y * 4 - 2, 0, CH - MC_COARSE_WIN);
    if (ti == 0) gcBest = 0xFFFFFFFF;
    gcX[ti] = CXc.Load(int3(x0 + ti % MC_COARSE_WIN, y0 + ti / MC_COARSE_WIN, 0));
    for (uint k = ti; k < CSPAN * CSPAN; k += 64) {
        int wx = clamp(x0 - MC_COARSE_RANGE + (int)(k % CSPAN), 0, CW - 1);
        int wy = clamp(y0 - MC_COARSE_RANGE + (int)(k / CSPAN), 0, CH - 1);
        gcY[k] = CYc.Load(int3(wx, wy, 0));
    }
    GroupMemoryBarrierWithGroupSync();
    uint best = 0xFFFFFFFF;
    for (uint idx = ti; idx < CN * CN; idx += 64) {
        int dx = (int)(idx % CN) - MC_COARSE_RANGE, dy = (int)(idx / CN) - MC_COARSE_RANGE;
        int xx = x0 + dx, yy = y0 + dy;
        if (xx < 0 || yy < 0 || xx > CW - MC_COARSE_WIN || yy > CH - MC_COARSE_WIN) continue;
        uint s = 0;
        [unroll] for (int j = 0; j < MC_COARSE_WIN; j++)
            [unroll] for (int i = 0; i < MC_COARSE_WIN; i++)
                s += (uint)abs((int)gcX[j * MC_COARSE_WIN + i] - (int)gcY[(dy + MC_COARSE_RANGE + j) * CSPAN + dx + MC_COARSE_RANGE + i]);
        uint cost = s + MC_COARSE_LAMBDA * (uint)(abs(dx) + abs(dy));
        best = min(best, (cost << 10) | idx);
    }
    InterlockedMin(gcBest, best);
    GroupMemoryBarrierWithGroupSync();
    if (ti == 0) {
        uint idx = gcBest & 1023;
        CoarseOut[gid.y * BW + gid.x] = int2(((int)(idx % CN) - MC_COARSE_RANGE) * MC_COARSE_DIV, ((int)(idx / CN) - MC_COARSE_RANGE) * MC_COARSE_DIV);
    }
}

// ------------------------------------------------------------------ global-motion histogram
StructuredBuffer<int2> HistSrc2 : register(t0);
StructuredBuffer<int4> HistSrc4 : register(t1);
RWStructuredBuffer<uint> Hist : register(u0);
RWStructuredBuffer<int2> Modes : register(u1);

[numthreads(64, 1, 1)]
void cs_hist(uint3 id : SV_DispatchThreadID) {
    if ((int)id.x >= BW * BH) return;
    int2 v = MePass == 0 ? HistSrc2[id.x] : HistSrc4[id.x].xy;
    if (abs(v.x) > MC_HIST_RANGE || abs(v.y) > MC_HIST_RANGE) return;
    InterlockedAdd(Hist[(v.y + MC_HIST_RANGE) * HSIDE + v.x + MC_HIST_RANGE], 1);
}

groupshared uint gMax;
// Most frequent vector (ties: lowest bin) into Modes[Slot]; (0,0) for an empty histogram.
[numthreads(1024, 1, 1)]
void cs_argmax(uint ti : SV_GroupIndex) {
    if (ti == 0) gMax = 0;
    GroupMemoryBarrierWithGroupSync();
    uint best = 0;
    for (uint i = ti; i < HSIDE * HSIDE; i += 1024) {
        uint c = Hist[i];
        if (c) best = max(best, (c << 17) | (0x1FFFF - i));
    }
    InterlockedMax(gMax, best);
    GroupMemoryBarrierWithGroupSync();
    if (ti == 0) {
        uint i = 0x1FFFF - (gMax & 0x1FFFF);
        Modes[Slot] = gMax == 0 ? int2(0, 0) : int2((int)(i % HSIDE) - MC_HIST_RANGE, (int)(i / HSIDE) - MC_HIST_RANGE);
    }
}

// ------------------------------------------------------------------ block matching passes
Texture2D<uint> MX : register(t0);
Texture2D<uint> MY : register(t1);
StructuredBuffer<int4> Temporal : register(t2);
StructuredBuffer<int2> CoarseV : register(t3);
StructuredBuffer<int2> P1In : register(t4);
StructuredBuffer<int2> GlobalV : register(t5);
RWStructuredBuffer<int2> P1Out : register(u0);
RWStructuredBuffer<int4> FieldOut : register(u1);
RWByteAddressBuffer SceneCounter : register(u2);

groupshared uint gX[256];
groupshared uint gSad[12];
groupshared int2 gCand[12];
groupshared int gN;
groupshared int2 gBestV;
groupshared uint gBestCost, gBestSad;

bool me_valid(int x0, int y0, int2 v) {
    int x = x0 + v.x, y = y0 + v.y;
    return x >= 0 && y >= 0 && x <= PW - MC_BLOCK && y <= PH - MC_BLOCK;
}

// Each thread adds the SAD of its 4 pixels (row ti/4, columns (ti%4)*4..+3) for every candidate.
void me_eval(uint ti, int x0, int y0) {
    if (ti < 12) gSad[ti] = 0;
    GroupMemoryBarrierWithGroupSync();
    int row = ti / 4, col = (ti % 4) * 4;
    for (int c = 0; c < gN; c++) {
        int2 v = gCand[c];
        if (!me_valid(x0, y0, v)) continue;
        uint s = 0;
        [unroll] for (int i = 0; i < 4; i++)
            s += (uint)abs((int)gX[row * 16 + col + i] - (int)MY.Load(int3(x0 + v.x + col + i, y0 + v.y + row, 0)));
        InterlockedAdd(gSad[c], s);
    }
    GroupMemoryBarrierWithGroupSync();
}

void me_pick(int x0, int y0) {
    for (int c = 0; c < gN; c++) {
        int2 v = gCand[c];
        if (!me_valid(x0, y0, v)) continue;
        uint cost = gSad[c] + MC_LAMBDA * (uint)(abs(v.x) + abs(v.y));
        if (cost < gBestCost) { gBestCost = cost; gBestV = v; gBestSad = gSad[c]; }
    }
}

[numthreads(64, 1, 1)]
void cs_me(uint3 gid : SV_GroupID, uint ti : SV_GroupIndex) {
    int bx = gid.x, by = gid.y, b = by * BW + bx;
    int x0 = bx * MC_BLOCK, y0 = by * MC_BLOCK;
    for (uint k = ti; k < 256; k += 64) gX[k] = MX.Load(int3(x0 + k % 16, y0 + k / 16, 0));
    if (ti == 0) {
        int n = 0;
        if (MePass == 1) {
            gCand[n++] = int2(0, 0);
            gCand[n++] = Temporal[b].xy;
            gCand[n++] = CoarseV[b];
            if (bx + 1 < BW) gCand[n++] = Temporal[b + 1].xy;
            if (by + 1 < BH) gCand[n++] = Temporal[b + BW].xy;
            if (bx > 0) gCand[n++] = CoarseV[b - 1];
            if (bx + 1 < BW) gCand[n++] = CoarseV[b + 1];
            if (by > 0) gCand[n++] = CoarseV[b - BW];
            if (by + 1 < BH) gCand[n++] = CoarseV[b + BW];
            gCand[n++] = GlobalV[0];
            gCand[n++] = GlobalV[1];
        } else {
            gCand[n++] = P1In[b];
            if (bx > 0) gCand[n++] = P1In[b - 1];
            if (bx + 1 < BW) gCand[n++] = P1In[b + 1];
            if (by > 0) gCand[n++] = P1In[b - BW];
            if (by + 1 < BH) gCand[n++] = P1In[b + BW];
        }
        gN = n;
        gBestCost = 0xFFFFFFFF; gBestSad = 0; gBestV = int2(0, 0);
    }
    GroupMemoryBarrierWithGroupSync();
    me_eval(ti, x0, y0);
    if (ti == 0) {
        me_pick(x0, y0);
        int2 c0 = gBestV;
        gCand[0] = c0 + int2(-1, -1); gCand[1] = c0 + int2(0, -1); gCand[2] = c0 + int2(1, -1);
        gCand[3] = c0 + int2(-1, 0);  gCand[4] = c0 + int2(1, 0);
        gCand[5] = c0 + int2(-1, 1);  gCand[6] = c0 + int2(0, 1);  gCand[7] = c0 + int2(1, 1);
        gN = 8;
    }
    GroupMemoryBarrierWithGroupSync();
    me_eval(ti, x0, y0);
    if (ti == 0) {
        me_pick(x0, y0);
        if (MePass == 1) {
            P1Out[b] = gBestV;
        } else {
            FieldOut[b] = int4(gBestV, (int)gBestSad, 0);
            if (Slot != 0 && gBestSad > MC_SCENE_BLOCK_COST) SceneCounter.InterlockedAdd(0, 1);
        }
    }
}

// ------------------------------------------------------------------ interpolation
Texture2D<uint> ALuma : register(t0);
Texture2D<uint> BLuma : register(t1);
StructuredBuffer<int4> Fwd : register(t2);
StructuredBuffer<int4> Bwd : register(t3);
RWStructuredBuffer<int4> PickOut : register(u0);

#define MC_INTERP_CANDS 14
groupshared int2 gIC[MC_INTERP_CANDS];
groupshared uint gBil[MC_INTERP_CANDS];

int2 disp(int2 v) { return (v * T + 128) >> 8; }
bool inside(int2 p) { return p.x >= 0 && p.y >= 0 && p.x <= PW - MC_BLOCK && p.y <= PH - MC_BLOCK; }
int lum(Texture2D<uint> t, int2 p) { return (int)t.Load(int3(clamp(p.x, 0, PW - 1), clamp(p.y, 0, PH - 1), 0)); }
// Block of the motion grid that contains pixel p (clamped to the padded picture).
int blk(int2 p) { uint2 q = (uint2)clamp(p, int2(0, 0), int2(PW - 1, PH - 1)) / MC_BLOCK; return (int)(q.y * (uint)BW + q.x); }

// Vector and mode of each block of the picture being made. The fields live on the grids of A
// (forward) and B (backward), not on this one, so a block also tries the vectors of the source
// blocks it would fetch from and of its neighbours, keeps the one whose two fetches agree best,
// and judges occlusion by the match costs of the source blocks that vector fetches from.
[numthreads(16, 16, 1)]
void cs_pick(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint ti : SV_GroupIndex) {
    int b = gid.y * BW + gid.x;
    int2 o0 = int2(gid.xy) * MC_BLOCK;
    int2 c = o0 + MC_BLOCK / 2;
    int2 px = o0 + int2(gt.xy);
    if (ti == 0) {
        int2 u0 = Fwd[b].xy, u1 = -Bwd[b].xy;
        gIC[0] = u0;
        gIC[1] = u1;
        gIC[2] = Fwd[blk(c - disp(u0))].xy;
        gIC[3] = -Bwd[blk(c + u0 - disp(u0))].xy;
        gIC[4] = Fwd[blk(c - disp(u1))].xy;
        gIC[5] = -Bwd[blk(c + u1 - disp(u1))].xy;
        // The neighbours' vectors, for blocks whose own source blocks hold neither side's motion.
        const int2 nb[4] = {int2(-MC_BLOCK, 0), int2(MC_BLOCK, 0), int2(0, -MC_BLOCK), int2(0, MC_BLOCK)};
        [unroll] for (int k = 0; k < 4; k++) {
            int n = blk(c + nb[k]);
            gIC[6 + 2 * k] = Fwd[n].xy;
            gIC[7 + 2 * k] = -Bwd[n].xy;
        }
    }
    if (ti < MC_INTERP_CANDS) gBil[ti] = 0;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (int k = 0; k < MC_INTERP_CANDS; k++) {
        int2 u = gIC[k], d = disp(u);
        InterlockedAdd(gBil[k], (uint)abs(lum(ALuma, px - d) - lum(BLuma, px + u - d)));
    }
    GroupMemoryBarrierWithGroupSync();
    if (ti != 0) return;
    int best = 0;
    [unroll] for (int j = 1; j < MC_INTERP_CANDS; j++) if (gBil[j] < gBil[best]) best = j;
    int2 v = gIC[best], d = disp(v);
    uint cf = (uint)Fwd[blk(c - d)].z, cb = (uint)Bwd[blk(c + v - d)].z;
    int mode = cf > MC_OCC_MUL * cb + MC_OCC_ADD ? 1 : (cb > MC_OCC_MUL * cf + MC_OCC_ADD ? 2 : 0);  // 0 both, 1 A only, 2 B only
    bool inA = inside(o0 - d), inB = inside(o0 + v - d);
    if (mode == 0) {
        if (!inA && inB) mode = 2;
        else if (inA && !inB) mode = 1;
    }
    PickOut[b] = int4(v, mode, 0);
}

Texture2D<float4> AFull : register(t0);   // A as shown (with subtitles)
Texture2D<float4> AClean : register(t1);  // A without subtitles (the same texture when there are none)
Texture2D<float4> BClean : register(t2);
StructuredBuffer<int4> Pick : register(t3);
ByteAddressBuffer Scene : register(t4);
RWTexture2D<unorm float4> Out : register(u0);

// One block's prediction of pixel px.
uint3 predict(int4 pk, int2 px) {
    int2 d = disp(pk.xy);
    uint3 a = rgba8(AClean, px - d).rgb, c = rgba8(BClean, px + pk.xy - d).rgb;
    return pk.z == 0 ? (a + c + 1) >> 1 : (pk.z == 1 ? a : c);
}

#if MC_BLOCK != 16
#error cs_interp assumes 16-pixel blocks (32 half pixels)
#endif
// Overlapped blocks: every pixel blends the predictions of the four nearest block centres,
// bilinearly, so neighbouring blocks with different vectors or modes meet without a seam.
[numthreads(16, 16, 1)]
void cs_interp(uint3 id : SV_DispatchThreadID) {
    int2 px = int2(id.xy);
    if (px.x >= W || px.y >= H) return;
    if (HasOverlay != 0) {
        uint4 f = rgba8(AFull, px);
        if (any(f != rgba8(AClean, px))) { Out[px] = float4(f.rgb / 255.0, 1); return; }
    }
    uint3 r;
    if (Scene.Load(0) * 2 > (uint)(BW * BH)) {
        r = (rgba8(AClean, px).rgb * (256 - T) + rgba8(BClean, px).rgb * T + 128) >> 8;
    } else {
        // Position in half pixels relative to the first block centre; 2 * MC_BLOCK half pixels per block.
        int2 g = px * 2 + 1 - MC_BLOCK;
        int2 b0 = g >> 5, w = g & 31;
        int2 lo = clamp(b0, int2(0, 0), int2(BW - 1, BH - 1)), hi = clamp(b0 + 1, int2(0, 0), int2(BW - 1, BH - 1));
        uint3 s = predict(Pick[lo.y * BW + lo.x], px) * (uint)((32 - w.x) * (32 - w.y))
                + predict(Pick[lo.y * BW + hi.x], px) * (uint)(w.x * (32 - w.y))
                + predict(Pick[hi.y * BW + lo.x], px) * (uint)((32 - w.x) * w.y)
                + predict(Pick[hi.y * BW + hi.x], px) * (uint)(w.x * w.y);
        r = (s + 512) >> 10;
    }
    Out[px] = float4(r / 255.0, 1);
}
