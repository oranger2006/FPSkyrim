// crosshair.h - host-drawn crosshair.
//
// The guest's HUD is not exported, so the aim point has to come from the host. Geometry is built
// entirely in the vertex shader from SV_VertexID: no vertex buffer and, more importantly, no input
// layout, which is what made the first attempt collapse into a one-pixel streak.
#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstring>

struct CjCrosshair
{
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    ID3D11Buffer*       cb = nullptr;
    ID3D11BlendState*   blend = nullptr;
    bool                ready = false;

    float size  = 11.0f;   // half length of a bar, in pixels
    float thick = 2.0f;
    float gap   = 5.0f;
};

static const char* kCrossShader = R"(
cbuffer P : register(b0) { float4 rect; float4 color; };
struct VSOut { float4 pos : SV_Position; };
VSOut VSMain( uint id : SV_VertexID )
{
    // two triangles of a quad, corners in 0..1 space
    float2 uv[6] = { float2(0,0), float2(1,0), float2(1,1), float2(0,0), float2(1,1), float2(0,1) };
    VSOut o;
    o.pos = float4( lerp( rect.xy, rect.zw, uv[id] ), 0.0, 1.0 );
    return o;
}
float4 PSMain( VSOut i ) : SV_Target { return color; }
)";

static bool CjInitCrosshair( ID3D11Device* dev, CjCrosshair& c )
{
    if( c.ready || !dev ) return c.ready;

    ID3DBlob* vsb = nullptr; ID3DBlob* psb = nullptr; ID3DBlob* err = nullptr;
    if( FAILED( D3DCompile( kCrossShader, strlen( kCrossShader ), nullptr, nullptr, nullptr,
                            "VSMain", "vs_5_0", 0, 0, &vsb, &err ) ) )
        return false;
    if( FAILED( D3DCompile( kCrossShader, strlen( kCrossShader ), nullptr, nullptr, nullptr,
                            "PSMain", "ps_5_0", 0, 0, &psb, &err ) ) )
    {
        vsb->Release();
        return false;
    }
    dev->CreateVertexShader( vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &c.vs );
    dev->CreatePixelShader( psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &c.ps );
    vsb->Release(); psb->Release();

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof( float ) * 8;           // rect + colour
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    dev->CreateBuffer( &bd, nullptr, &c.cb );

    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState( &bl, &c.blend );

    c.ready = c.vs && c.ps && c.cb;
    return c.ready;
}

// w/h are the real backbuffer pixels. Bars are placed in pixels, converted to clip space here.
static void CjDrawCrosshair( ID3D11DeviceContext* ctx, CjCrosshair& c, float w, float h, bool draw )
{
    if( !c.ready || !ctx || !draw || w < 32.0f || h < 32.0f ) return;

    auto toClipX = [w]( float px ) { return px / w * 2.0f - 1.0f; };
    auto toClipY = [h]( float py ) { return 1.0f - py / h * 2.0f; };

    const float cx = w * 0.5f, cy = h * 0.5f;
    const float t = c.thick * 0.5f, g = c.gap, s = c.size;
    const float colour[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

    struct Bar { float x0, y0, x1, y1; };
    const Bar bars[4] = {
        { cx - g - s, cy - t, cx - g,     cy + t },      // left
        { cx + g,     cy - t, cx + g + s, cy + t },      // right
        { cx - t,     cy - g - s, cx + t, cy - g },      // up
        { cx - t,     cy + g,     cx + t, cy + g + s },  // down
    };

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, w, h, 0.0f, 1.0f };
    ctx->RSSetViewports( 1, &vp );
    if( c.blend ) ctx->OMSetBlendState( c.blend, nullptr, 0xFFFFFFFF );
    ctx->IASetInputLayout( nullptr );
    ctx->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    ctx->VSSetShader( c.vs, nullptr, 0 );
    ctx->PSSetShader( c.ps, nullptr, 0 );
    ctx->VSSetConstantBuffers( 0, 1, &c.cb );
    ctx->PSSetConstantBuffers( 0, 1, &c.cb );

    for( int i = 0; i < 4; i++ )
    {
        D3D11_MAPPED_SUBRESOURCE ms{};
        if( FAILED( ctx->Map( c.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms ) ) ) return;
        float data[8] = {
            toClipX( bars[i].x0 ), toClipY( bars[i].y0 ),
            toClipX( bars[i].x1 ), toClipY( bars[i].y1 ),
            colour[0], colour[1], colour[2], colour[3]
        };
        memcpy( ms.pData, data, sizeof( data ) );
        ctx->Unmap( c.cb, 0 );
        ctx->Draw( 6, 0 );
    }
}

// Draw one axis-aligned quad given in clip space with a flat colour. Used for hit sparks, which are
// projected from a world point by the caller.
static void CjDrawQuad( ID3D11DeviceContext* ctx, CjCrosshair& c, float x0, float y0, float x1, float y1,
                        const float rgba[4] )
{
    if( !c.ready || !ctx ) return;

    D3D11_MAPPED_SUBRESOURCE ms{};
    if( FAILED( ctx->Map( c.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms ) ) ) return;
    float data[8] = { x0, y0, x1, y1, rgba[0], rgba[1], rgba[2], rgba[3] };
    memcpy( ms.pData, data, sizeof( data ) );
    ctx->Unmap( c.cb, 0 );

    if( c.blend ) ctx->OMSetBlendState( c.blend, nullptr, 0xFFFFFFFF );
    ctx->IASetInputLayout( nullptr );
    ctx->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    ctx->VSSetShader( c.vs, nullptr, 0 );
    ctx->PSSetShader( c.ps, nullptr, 0 );
    ctx->VSSetConstantBuffers( 0, 1, &c.cb );
    ctx->PSSetConstantBuffers( 0, 1, &c.cb );
    ctx->Draw( 6, 0 );
}