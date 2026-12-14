// glow.h - procedural radial glow, the base primitive for every effect the host draws.
//
// The earlier effects were flat coloured quads (crosshair.h's CjDrawQuad), which read as squares on
// screen. A muzzle/blood/spark particle has no texture in our overlay, so the falloff is computed in
// the pixel shader: a normalised radius shaped by a falloff exponent, an aspect ratio for streaks.
// Additive blending only touches rgb; destination alpha is left alone so the frame stays composited
// the way Skyrim expects.
#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstring>
#include <vector>

struct CjGlow
{
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    ID3D11Buffer*       cb = nullptr;
    ID3D11BlendState*   blend = nullptr;
    bool                ready = false;
};

static const char* kGlowShader = R"(
cbuffer G : register(b0) { float4 rect; float4 color; float4 params; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain( uint id : SV_VertexID )
{
    float2 uv[6] = { float2(0,0), float2(1,0), float2(1,1), float2(0,0), float2(1,1), float2(0,1) };
    VSOut o;
    o.pos = float4( lerp( rect.xy, rect.zw, uv[id] ), 0.0, 1.0 );
    o.uv  = uv[id];
    return o;
}
// rect  : clip-space box
// color : rgb = tint (can exceed 1 for HDR-ish punch), a = overall opacity
// params: x = falloff exponent (higher = harder core), y = aspect (>1 stretches horizontally)
float4 PSMain( VSOut i ) : SV_Target
{
    float2 p = i.uv * 2.0 - 1.0;
    p.x /= max( params.y, 0.001 );
    float r = saturate( 1.0 - length( p ) );
    float a = pow( r, max( params.x, 0.001 ) ) * color.a;
    return float4( color.rgb * a, a );
}
)";

static bool CjInitGlow( ID3D11Device* dev, CjGlow& g )
{
    if( g.ready || !dev ) return g.ready;

    ID3DBlob* vsb = nullptr; ID3DBlob* psb = nullptr;
    if( FAILED( D3DCompile( kGlowShader, strlen( kGlowShader ), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsb, nullptr ) ) ) return false;
    if( FAILED( D3DCompile( kGlowShader, strlen( kGlowShader ), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psb, nullptr ) ) ) { vsb->Release(); return false; }
    dev->CreateVertexShader( vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g.vs );
    dev->CreatePixelShader( psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g.ps );
    vsb->Release(); psb->Release();

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof( float ) * 12;          // rect + colour + params
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    dev->CreateBuffer( &bd, nullptr, &g.cb );

    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState( &bl, &g.blend );

    g.ready = g.vs && g.ps && g.cb && g.blend;
    return g.ready;
}

// Draws one glow. x0/y0/x1/y1 are clip space; rgb/alpha is the tint; falloff and aspect shape it.
static void CjDrawGlow( ID3D11DeviceContext* ctx, CjGlow& g, ID3D11SamplerState* /*unused*/,
                        float x0, float y0, float x1, float y1,
                        float r, float gr, float b, float a, float falloff, float aspect = 1.0f )
{
    if( !g.ready || !ctx ) return;

    D3D11_MAPPED_SUBRESOURCE ms{};
    if( FAILED( ctx->Map( g.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms ) ) ) return;
    float data[12] = { x0, y0, x1, y1, r, gr, b, a, falloff, aspect, 0.0f, 0.0f };
    memcpy( ms.pData, data, sizeof( data ) );
    ctx->Unmap( g.cb, 0 );

    if( g.blend ) ctx->OMSetBlendState( g.blend, nullptr, 0xFFFFFFFF );
    ctx->IASetInputLayout( nullptr );
    ctx->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    ctx->VSSetShader( g.vs, nullptr, 0 );
    ctx->PSSetShader( g.ps, nullptr, 0 );
    ctx->VSSetConstantBuffers( 0, 1, &g.cb );
    ctx->PSSetConstantBuffers( 0, 1, &g.cb );
    ctx->Draw( 6, 0 );
}
