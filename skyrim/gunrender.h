// gunrender.h - draws the converted CS viewmodel with our own D3D11 pipeline.
//
// No engine objects are touched: this is a vertex buffer, an index buffer, a texture and two
// matrices, drawn into the frame the game is already building. That is why it cannot take the
// game down the way a hand-built BSTriShape did.
#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "viewmodel.h"   // CjMesh, CjLoadMesh, CjLoadBMP
#include "skinsys.h"      // CjSkin, CjLoadSkin, CjBuildBind, CjBuildFrame

static void Log(const char* fmt, ...);   // plugin.cpp

struct CjGunState
{
    ID3D11Buffer*             vb = nullptr;
    ID3D11Buffer*             ib = nullptr;
    ID3D11Texture2D*          tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11VertexShader*       vs = nullptr;
    ID3D11PixelShader*        ps = nullptr;
    ID3D11InputLayout*        layout = nullptr;
    ID3D11Buffer*             cb = nullptr;
    ID3D11SamplerState*       smp = nullptr;
    ID3D11RasterizerState*    rast = nullptr;
    UINT                      indexCount = 0;
    CjSkin                    skin;
    std::vector<float>        bindInv;
    float                     animTime = 0.0f;
    int                       seqIdle = -1, seqFire = -1, seqCur = -1;
    bool                      ready = false;
    float                     scale = 1.0f;
    float                     offX = 0.0f, offY = 0.0f, offZ = 0.0f;
    std::vector<float>        bindDummy;
};

static CjGunState g_gun;

static const char* kGunShader = R"(
cbuffer Params : register(b0)
{
    float4x4 mvp;
    float4x4 bones[64];
    float4   tint;
};
struct VSIn  { float3 pos : POSITION; float2 uv : TEXCOORD0; float3 nrm : NORMAL; float bone : TEXCOORD1; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float3 nrm : NORMAL; };
VSOut VSMain(VSIn i)
{
    VSOut o;
    float4x4 b = bones[(uint)i.bone];
    float4 local = mul(float4(i.pos, 1.0), b);
    o.pos = mul(local, mvp);
    o.uv  = i.uv;
    o.nrm = mul(float4(i.nrm, 0.0), (float3x3)b).xyz;
    return o;
}
Texture2D tex : register(t0);
SamplerState smp : register(s0);
float4 PSMain(VSOut i) : SV_Target
{
    float4 c = tex.Sample(smp, i.uv);
    float  l = saturate(dot(normalize(i.nrm), normalize(float3(0.3, 0.5, -0.8)))) * 0.8 + 0.4;
    return float4(c.rgb * l * tint.rgb, 1.0);
}
)";

// Column-major 4x4 multiply, enough for our own use.
static void CjMul(const float a[16], const float b[16], float out[16])
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = s;
        }
}

static void CjLoadGunConfig()
{
    char ini[MAX_PATH]{};
    GetModuleFileNameA(nullptr, ini, MAX_PATH);
    char* slash = strrchr(ini, '\\');
    if (slash) *slash = 0;
    strcat_s(ini, "\\Data\\SKSE\\Plugins\\CjBridge.ini");

    char buf[64]{};
    auto readFloat = [&](const char* key, float def) {
        GetPrivateProfileStringA("Viewmodel", key, "", buf, sizeof(buf), ini);
        return buf[0] ? (float)atof(buf) : def;
    };
    if (!g_gun.skin.loaded) {
        if (CjLoadSkin((std::string(ini).substr(0, std::string(ini).find_last_of('\\') + 1) + "v_ak47_anim.bin").c_str(), g_gun.skin)) {
            CjBuildBind(g_gun.skin, g_gun.bindDummy, g_gun.bindInv);
            g_gun.seqIdle = g_gun.skin.FindSeq("idle1");
            g_gun.seqFire = g_gun.skin.FindSeq("shoot1");
            g_gun.seqCur = g_gun.seqIdle >= 0 ? g_gun.seqIdle : 0;
            Log("gun: skin %zu bones, %zu seqs (idle=%d fire=%d)", g_gun.skin.bones.size(), g_gun.skin.seqs.size(), g_gun.seqIdle, g_gun.seqFire);
        } else {
            Log("gun: anim load failed");
        }
    }

    g_gun.scale = readFloat("Scale", 1.0f);
    g_gun.offX = readFloat("OffX", 6.0f);
    g_gun.offY = readFloat("OffY", -5.0f);
    g_gun.offZ = readFloat("OffZ", 12.0f);
}

static bool CjInitGun(ID3D11Device* dev)
{
    if (g_gun.ready || !dev)
        return g_gun.ready;

    char base[MAX_PATH]{};
    GetModuleFileNameA(nullptr, base, MAX_PATH);
    char* slash = strrchr(base, '\\');
    if (slash) *slash = 0;
    const std::string dir = std::string(base) + "\\Data\\SKSE\\Plugins\\CjBridge\\";

    CjMesh mesh;
    if (!CjLoadMesh((dir + "v_ak47.bin").c_str(), mesh)) {
        Log("gun: mesh load failed");
        return false;
    }

    // interleaved pos/uv/nrm
    std::vector<uint8_t> vtx(mesh.verts.size() * 36);
    for (size_t i = 0; i < mesh.verts.size(); ++i) {
        float* p = (float*)(vtx.data() + i * 36);
        p[0] = mesh.verts[i].pos[0]; p[1] = mesh.verts[i].pos[1]; p[2] = mesh.verts[i].pos[2];
        p[3] = mesh.verts[i].uv[0];  p[4] = mesh.verts[i].uv[1];
        p[5] = mesh.verts[i].nrm[0]; p[6] = mesh.verts[i].nrm[1]; p[7] = mesh.verts[i].nrm[2];
        p[8] = (i < mesh.bones.size()) ? (float)mesh.bones[i] : 0.0f;
    }

    std::vector<uint16_t> idx(mesh.indices.size());
    for (size_t i = 0; i < mesh.indices.size(); ++i)
        idx[i] = (uint16_t)mesh.indices[i];

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = (UINT)vtx.size(); bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vi{ vtx.data(), 0, 0 };
    dev->CreateBuffer(&bd, &vi, &g_gun.vb);

    bd.ByteWidth = (UINT)(idx.size() * 2);
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA ii{ idx.data(), 0, 0 };
    dev->CreateBuffer(&bd, &ii, &g_gun.ib);
    g_gun.indexCount = (UINT)idx.size();

    bd.ByteWidth = 64 + 64 * 64 + 16;   // mvp + 64 bone matrices + tint
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    dev->CreateBuffer(&bd, nullptr, &g_gun.cb);

    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (CjLoadBMP((dir + "v_ak47_0.bmp").c_str(), rgba, w, h)) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd{ rgba.data(), (UINT)w * 4, 0 };
        if (SUCCEEDED(dev->CreateTexture2D(&td, &sd, &g_gun.tex)))
            dev->CreateShaderResourceView(g_gun.tex, nullptr, &g_gun.srv);
    }

    ID3DBlob* vsb = nullptr; ID3DBlob* psb = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(D3DCompile(kGunShader, strlen(kGunShader), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsb, &err))) {
        Log("gun: vs compile failed %s", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    if (FAILED(D3DCompile(kGunShader, strlen(kGunShader), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psb, &err))) {
        Log("gun: ps compile failed %s", err ? (const char*)err->GetBufferPointer() : "?");
        vsb->Release();
        return false;
    }
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_gun.vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_gun.ps);

    D3D11_INPUT_ELEMENT_DESC elems[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT,       0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    dev->CreateInputLayout(elems, 4, vsb->GetBufferPointer(), vsb->GetBufferSize(), &g_gun.layout);
    vsb->Release(); psb->Release();

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    dev->CreateSamplerState(&sd, &g_gun.smp);

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    dev->CreateRasterizerState(&rd, &g_gun.rast);

    CjLoadGunConfig();
    g_gun.ready = g_gun.vb && g_gun.ib && g_gun.vs && g_gun.ps;
    Log("gun: ready=%d verts=%zu tris=%zu scale=%.2f off=(%.1f %.1f %.1f)",
        (int)g_gun.ready, mesh.verts.size(), mesh.indices.size() / 3, g_gun.scale, g_gun.offX, g_gun.offY, g_gun.offZ);
    return g_gun.ready;
}

// Basis rows come from the host camera path: forward, right, up.
static void CjDrawGun(ID3D11DeviceContext* ctx, float w, float h, const float pos[3], const float fwd[3],
                      const float right[3], const float up[3], float fovDeg)
{
    if (!g_gun.ready || !ctx)
        return;

    // view space: x right, y up, z forward
    float r[3] = { right[0], right[1], right[2] };
    float u[3] = { up[0], up[1], up[2] };
    float f[3] = { fwd[0], fwd[1], fwd[2] };

    const float aspect = (h > 0.0f) ? (w / h) : 1.777f;
    const float fovY = 2.0f * atanf(tanf(fovDeg * 3.14159265f / 360.0f) / aspect);
    const float n = 1.0f, fa = 1000.0f;
    const float yScale = 1.0f / tanf(fovY * 0.5f);
    const float xScale = yScale / aspect;

    float proj[16] = {};
    proj[0] = xScale; proj[5] = yScale;
    proj[10] = fa / (fa - n); proj[11] = 1.0f;
    proj[14] = -(fa * n) / (fa - n);

    // Object -> view: translate by the configured offset, scale down, then camera basis.
    const float s = g_gun.scale;
    const float ox = g_gun.offX, oy = g_gun.offY, oz = g_gun.offZ;
    auto toView = [&](float x, float y, float z, float out[3]) {
        const float sx = x * s + ox, sy = y * s + oy, sz = z * s + oz;
        out[0] = sx * r[0] + sy * r[1] + sz * r[2];
        out[1] = sx * u[0] + sy * u[1] + sz * u[2];
        out[2] = sx * f[0] + sy * f[1] + sz * f[2];
    };
    (void)pos; (void)toView;

    // model matrix: scale + offset expressed in camera space, then view basis as a rotation
    float model[16] = {};
    model[0] = s * r[0]; model[4] = s * r[1]; model[8] = s * r[2];
    model[1] = s * u[0]; model[5] = s * u[1]; model[9] = s * u[2];
    model[2] = s * f[0]; model[6] = s * f[1]; model[10] = s * f[2];
    model[12] = ox * r[0] + oy * r[1] + oz * r[2];
    model[13] = ox * u[0] + oy * u[1] + oz * u[2];
    model[14] = ox * f[0] + oy * f[1] + oz * f[2];
    model[15] = 1.0f;

    float mvp[16];
    CjMul(proj, model, mvp);

    D3D11_MAPPED_SUBRESOURCE ms{};
    if (FAILED(ctx->Map(g_gun.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms)))
        return;
    memcpy(ms.pData, mvp, sizeof(mvp));

    static float boneMats[16 * kMaxBones];
    CjMatIdentity(boneMats);
    if (g_gun.skin.loaded && g_gun.seqCur >= 0 && g_gun.seqCur < (int)g_gun.skin.seqs.size()) {
        g_gun.animTime += 1.0f / 60.0f;
        CjBuildFrame(g_gun.skin, g_gun.skin.seqs[g_gun.seqCur], g_gun.animTime, g_gun.bindInv, boneMats);
    }
    memcpy((uint8_t*)ms.pData + 64, boneMats, sizeof(boneMats));

    float tint[4] = { 1, 1, 1, 1 };
    memcpy((uint8_t*)ms.pData + 64 + sizeof(boneMats), tint, sizeof(tint));
    ctx->Unmap(g_gun.cb, 0);

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, w, h, 0.0f, 1.0f };
    ctx->RSSetViewports(1, &vp);
    if (g_gun.rast) ctx->RSSetState(g_gun.rast);
    UINT stride = 36, offset = 0;
    ctx->IASetVertexBuffers(0, 1, &g_gun.vb, &stride, &offset);
    ctx->IASetIndexBuffer(g_gun.ib, DXGI_FORMAT_R16_UINT, 0);
    ctx->IASetInputLayout(g_gun.layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(g_gun.vs, nullptr, 0);
    ctx->PSSetShader(g_gun.ps, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &g_gun.cb);
    ctx->PSSetConstantBuffers(0, 1, &g_gun.cb);
    if (g_gun.srv) ctx->PSSetShaderResources(0, 1, &g_gun.srv);
    if (g_gun.smp) ctx->PSSetSamplers(0, 1, &g_gun.smp);
    ctx->DrawIndexed(g_gun.indexCount, 0, 0);
}
