// flashfx.h - textured muzzle flash drawn by the host.
//
// The guest's own flash is an additive quad; on a transparent background that lands as a black
// square, so the flash is drawn here from a small texture instead (flash.bmp next to the plugin).
// flash.bmp carries a real alpha channel: the black backdrop has been keyed out (alpha = luminance),
// so the sprite no longer depends on additive blending to hide its background. A 32bpp bmp is
// composited premultiplied-over; a legacy 24bpp bmp keeps the old additive path.
#pragma once

#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstring>
#include "viewmodel.h"   // CjMesh / CjLoadBMP

struct CjFlash
{
    ID3D11Texture2D*          tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11VertexShader*       vs = nullptr;
    ID3D11PixelShader*        ps = nullptr;
    ID3D11Buffer*             vb = nullptr;
    ID3D11BlendState*         blendAdd = nullptr;    // legacy 24bpp texture path
    ID3D11BlendState*         blendOver = nullptr;    // alpha-keyed texture path (premultiplied)
    bool                      alphaKeyed = false;
    bool                      ready = false;
    int                       w = 0, h = 0;
};

static const char* kFlashShader = R"(
cbuffer Q : register(b0) { float4 rect; float4 tint; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain( uint id : SV_VertexID )
{
    float2 uv[6] = { float2(0,0), float2(1,0), float2(1,1), float2(0,0), float2(1,1), float2(0,1) };
    VSOut o;
    o.pos = float4( lerp( rect.xy, rect.zw, uv[id] ), 0.0, 1.0 );
    o.uv  = float2( uv[id].x, 1.0 - uv[id].y );
    return o;
}
Texture2D tex : register(t0);
SamplerState smp : register(s0);
float4 PSMain( VSOut i ) : SV_Target
{
    float4 c = tex.Sample( smp, i.uv );
    return float4( c.rgb * tint.rgb, c.a );   // premultiplied when the bmp carries a keyed alpha
}
)";

static bool CjInitFlash( ID3D11Device* dev, CjFlash& f, const char* bmpPath )
{
    if( f.ready || !dev ) return f.ready;

    // The BMP loader is mesh oriented; read the file directly instead.
    FILE* fp = nullptr;
    if( fopen_s( &fp, bmpPath, "rb" ) != 0 || !fp ) return false;
    unsigned char hdr[54];
    if( fread( hdr, 1, 54, fp ) != 54 ) { fclose( fp ); return false; }
    int w = *(int*)&hdr[18], h = *(int*)&hdr[22];
    const int bpp = *(short*)&hdr[28];
    const unsigned int pixOff = *(unsigned int*)&hdr[10];   // a V4 header pushes the pixels past 54
    if( ( bpp != 24 && bpp != 32 ) || w <= 0 || h <= 0 || w > 512 || h > 512 ) { fclose( fp ); return false; }
    if( _fseeki64( fp, (long long)pixOff, SEEK_SET ) != 0 ) { fclose( fp ); return false; }

    const int bytes  = bpp / 8;
    const int rowRaw = w * bytes;
    const int rowPad = (rowRaw + 3) & ~3;
    std::vector<unsigned char> pix((size_t)w * h * 4);
    std::vector<unsigned char> row(rowPad);
    for( int y = 0; y < h; ++y ) {
        if( fread( row.data(), 1, rowPad, fp ) != (size_t)rowPad ) { fclose( fp ); return false; }
        const int dstY = h - 1 - y;
        for( int x = 0; x < w; ++x ) {
            const unsigned char b = row[x*bytes+0], g = row[x*bytes+1], r = row[x*bytes+2];
            unsigned char* dst = pix.data() + ((size_t)dstY * w + x) * 4;
            dst[0] = r; dst[1] = g; dst[2] = b;
            dst[3] = bytes == 4 ? row[x*4+3] : 255;   // keyed-out background: alpha 0
        }
    }
    fclose( fp );

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{ pix.data(), (UINT)w * 4, 0 };
    if( FAILED( dev->CreateTexture2D( &td, &sd, &f.tex ) ) ) return false;
    if( FAILED( dev->CreateShaderResourceView( f.tex, nullptr, &f.srv ) ) ) return false;

    ID3DBlob* vsb = nullptr; ID3DBlob* psb = nullptr;
    if( FAILED( D3DCompile( kFlashShader, strlen( kFlashShader ), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsb, nullptr ) ) ) return false;
    if( FAILED( D3DCompile( kFlashShader, strlen( kFlashShader ), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psb, nullptr ) ) ) { vsb->Release(); return false; }
    dev->CreateVertexShader( vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &f.vs );
    dev->CreatePixelShader( psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &f.ps );
    vsb->Release(); psb->Release();

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof( float ) * 8;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    dev->CreateBuffer( &bd, nullptr, &f.vb );

    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;          // additive
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState( &bl, &f.blendAdd );

    // The colour stored in a 32bpp flash bmp is already "light over black", i.e. premultiplied, so
    // the matching blend is ONE / INV_SRC_ALPHA: the keyed background contributes nothing and also
    // does not cut a hole in the scene behind it.
    f.alphaKeyed = ( bytes == 4 );
    D3D11_BLEND_DESC bo = bl;
    bo.RenderTarget[0].SrcBlend   = D3D11_BLEND_ONE;
    bo.RenderTarget[0].DestBlend  = D3D11_BLEND_INV_SRC_ALPHA;
    dev->CreateBlendState( &bo, &f.blendOver );

    f.w = w; f.h = h;
    f.ready = f.tex && f.srv && f.vs && f.ps && f.vb && ( f.alphaKeyed ? f.blendOver : f.blendAdd );
    return f.ready;
}

// rect is in clip space; fade scales the tint.
static void CjDrawFlashTex( ID3D11DeviceContext* ctx, CjFlash& f, ID3D11SamplerState* smp,
                            float x0, float y0, float x1, float y1, float fade )
{
    if( !f.ready || !ctx ) return;

    D3D11_MAPPED_SUBRESOURCE ms{};
    if( FAILED( ctx->Map( f.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms ) ) ) return;
    float data[8] = { x0, y0, x1, y1, 3.0f * fade, 2.6f * fade, 1.6f * fade, 1.0f };
    memcpy( ms.pData, data, sizeof( data ) );
    ctx->Unmap( f.vb, 0 );

    ID3D11BlendState* bs = f.alphaKeyed ? f.blendOver : f.blendAdd;
    if( bs ) ctx->OMSetBlendState( bs, nullptr, 0xFFFFFFFF );
    ctx->IASetInputLayout( nullptr );
    ctx->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    ctx->VSSetShader( f.vs, nullptr, 0 );
    ctx->PSSetShader( f.ps, nullptr, 0 );
    ctx->VSSetConstantBuffers( 0, 1, &f.vb );
    ctx->PSSetConstantBuffers( 0, 1, &f.vb );
    ctx->PSSetShaderResources( 0, 1, &f.srv );
    if( smp ) ctx->PSSetSamplers( 0, 1, &smp );
    ctx->Draw( 6, 0 );
}
