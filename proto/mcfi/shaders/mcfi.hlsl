// Engine B: D3D11 compute shaders. Same integer algorithm as cpu_engine.cpp, so the two
// outputs can be compared bit for bit. Parameters (BLOCK, CRANGE, ...) come in as macros.

cbuffer Params : register(b0) {
    int W, H, BW, BH;
    int CW, CH, T, MePass;
    int CountScene, pad0, pad1, pad2;
};

#define CN (2 * CRANGE + 1)
#define CSPAN (CWINSZ + 2 * CRANGE)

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
groupshared uint gcX[CWINSZ * CWINSZ];
groupshared uint gcY[CSPAN * CSPAN];

[numthreads(64, 1, 1)]
void cs_coarse(uint3 gid : SV_GroupID, uint ti : SV_GroupIndex) {
    // 8x8 window around the block's 4x4 coarse footprint, shifted inwards at the edges.
    int x0 = clamp((int)gid.x * 4 - 2, 0, CW - CWINSZ), y0 = clamp((int)gid.y * 4 - 2, 0, CH - CWINSZ);
    if (ti == 0) gcBest = 0xFFFFFFFF;
    gcX[ti] = CXc.Load(int3(x0 + ti % CWINSZ, y0 + ti / CWINSZ, 0));
    for (uint k = ti; k < CSPAN * CSPAN; k += 64) {
        int wx = clamp(x0 - CRANGE + (int)(k % CSPAN), 0, CW - 1);
        int wy = clamp(y0 - CRANGE + (int)(k / CSPAN), 0, CH - 1);
        gcY[k] = CYc.Load(int3(wx, wy, 0));
    }
    GroupMemoryBarrierWithGroupSync();
    uint best = 0xFFFFFFFF;
    for (uint idx = ti; idx < CN * CN; idx += 64) {
        int dx = (int)(idx % CN) - CRANGE, dy = (int)(idx / CN) - CRANGE;
        int xx = x0 + dx, yy = y0 + dy;
        if (xx < 0 || yy < 0 || xx > CW - CWINSZ || yy > CH - CWINSZ) continue;
        uint s = 0;
        [unroll] for (int j = 0; j < CWINSZ; j++)
            [unroll] for (int i = 0; i < CWINSZ; i++)
                s += (uint)abs((int)gcX[j * CWINSZ + i] - (int)gcY[(dy + CRANGE + j) * CSPAN + dx + CRANGE + i]);
        uint cost = s + CLAMBDA * (uint)(abs(dx) + abs(dy));
        best = min(best, (cost << 10) | idx);
    }
    InterlockedMin(gcBest, best);
    GroupMemoryBarrierWithGroupSync();
    if (ti == 0) {
        uint idx = gcBest & 1023;
        CoarseOut[gid.y * BW + gid.x] = int2(((int)(idx % CN) - CRANGE) * CDIV, ((int)(idx / CN) - CRANGE) * CDIV);
    }
}

// ------------------------------------------------------------------ global-motion histogram
#define HSIDE (2 * HRANGE + 1)
StructuredBuffer<int2> HistSrc2 : register(t0);
StructuredBuffer<int4> HistSrc4 : register(t1);
RWStructuredBuffer<uint> Hist : register(u0);
RWStructuredBuffer<int2> Modes : register(u1);

void hist_add(int2 v) {
    if (abs(v.x) > HRANGE || abs(v.y) > HRANGE) return;
    InterlockedAdd(Hist[(v.y + HRANGE) * HSIDE + v.x + HRANGE], 1);
}
// MePass selects the source: 0 = int2 buffer (coarse vectors), 1 = int4 buffer (a field).
[numthreads(64, 1, 1)]
void cs_hist(uint3 id : SV_DispatchThreadID) {
    if ((int)id.x >= BW * BH) return;
    hist_add(MePass == 0 ? HistSrc2[id.x] : HistSrc4[id.x].xy);
}

groupshared uint gMax;
// Writes the most frequent vector (ties: lowest bin) to Modes[CountScene]; (0,0) if the histogram is empty.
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
        Modes[CountScene] = gMax == 0 ? int2(0, 0) : int2((int)(i % HSIDE) - HRANGE, (int)(i / HSIDE) - HRANGE);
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
    return x >= 0 && y >= 0 && x <= W - BLOCK && y <= H - BLOCK;
}

// Every thread adds the SAD of its 4 pixels (row ti/4, columns (ti%4)*4..+3) for each candidate.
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
        uint cost = gSad[c] + LAMBDA * (uint)(abs(v.x) + abs(v.y));
        if (cost < gBestCost) { gBestCost = cost; gBestV = v; gBestSad = gSad[c]; }
    }
}

[numthreads(64, 1, 1)]
void cs_me(uint3 gid : SV_GroupID, uint ti : SV_GroupIndex) {
    int bx = gid.x, by = gid.y, b = by * BW + bx;
    int x0 = bx * BLOCK, y0 = by * BLOCK;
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
            if (CountScene != 0 && gBestSad > SCENE_BLOCK_COST) SceneCounter.InterlockedAdd(0, 1);
        }
    }
}

// ------------------------------------------------------------------ interpolation
Texture2D<uint> AY : register(t0);
Texture2D<uint> BY : register(t1);
Texture2D<uint2> AUV : register(t2);
Texture2D<uint2> BUV : register(t3);
StructuredBuffer<int4> Fwd : register(t4);
StructuredBuffer<int4> Bwd : register(t5);
ByteAddressBuffer Scene : register(t6);
RWTexture2D<uint> OY : register(u0);
RWTexture2D<uint2> OUV : register(u1);

groupshared uint gBil[2];

int2 disp(int2 v) { return (v * T + 128) >> 8; }
bool inside(int2 p) { return p.x >= 0 && p.y >= 0 && p.x <= W - BLOCK && p.y <= H - BLOCK; }
uint ly(Texture2D<uint> t, int2 p) { return t.Load(int3(clamp(p.x, 0, W - 1), clamp(p.y, 0, H - 1), 0)); }
uint2 luv(Texture2D<uint2> t, int2 p) { return t.Load(int3(clamp(p.x, 0, W / 2 - 1), clamp(p.y, 0, H / 2 - 1), 0)); }

[numthreads(16, 16, 1)]
void cs_interp(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint ti : SV_GroupIndex) {
    int bx = gid.x, by = gid.y, b = by * BW + bx;
    int2 o0 = int2(bx * BLOCK, by * BLOCK);
    int2 px = o0 + int2(gt.xy);
    int2 vf = Fwd[b].xy, vr = -Bwd[b].xy;
    uint cf = (uint)Fwd[b].z, cb = (uint)Bwd[b].z;

    // Bilateral costs of both candidates (always computed so barriers stay in uniform flow).
    if (ti < 2) gBil[ti] = 0;
    GroupMemoryBarrierWithGroupSync();
    {
        int2 d = disp(vf);
        InterlockedAdd(gBil[0], (uint)abs((int)ly(AY, px - d) - (int)ly(BY, px + vf - d)));
        d = disp(vr);
        InterlockedAdd(gBil[1], (uint)abs((int)ly(AY, px - d) - (int)ly(BY, px + vr - d)));
    }
    GroupMemoryBarrierWithGroupSync();

    int2 cpx = int2(bx * (BLOCK / 2), by * (BLOCK / 2)) + int2(ti % 8, ti / 8);
    if (Scene.Load(0) * 2 > (uint)(BW * BH)) {
        uint a = ly(AY, px), c = ly(BY, px);
        OY[px] = (a * (256 - T) + c * T + 128) >> 8;
        if (ti < 64) {
            uint2 ca = luv(AUV, cpx), cc = luv(BUV, cpx);
            OUV[cpx] = (ca * (256 - T) + cc * T + 128) >> 8;
        }
        return;
    }

    int mode; int2 v;  // 0 both, 1 A only, 2 B only
    if (cf > OCC_MUL * cb + OCC_ADD) { mode = 1; v = vf; }
    else if (cb > OCC_MUL * cf + OCC_ADD) { mode = 2; v = vr; }
    else { mode = 0; v = gBil[1] < gBil[0] ? vr : vf; }

    int2 d = disp(v);
    int2 pa = o0 - d, pb = o0 + v - d;
    bool inA = inside(pa), inB = inside(pb);
    if (mode == 0) {
        if (!inA && inB) mode = 2;
        else if (inA && !inB) mode = 1;
    }

    uint a = ly(AY, pa + int2(gt.xy)), c = ly(BY, pb + int2(gt.xy));
    OY[px] = mode == 0 ? (a + c + 1) >> 1 : (mode == 1 ? a : c);

    if (ti < 64) {
        int2 c0 = o0 / 2;
        int2 ca0 = c0 - (d >> 1), cb0 = c0 + ((v - d) >> 1);
        int2 off = int2(ti % 8, ti / 8);
        uint2 ua = luv(AUV, ca0 + off), uc = luv(BUV, cb0 + off);
        OUV[c0 + off] = mode == 0 ? (ua + uc + 1) >> 1 : (mode == 1 ? ua : uc);
    }
}
