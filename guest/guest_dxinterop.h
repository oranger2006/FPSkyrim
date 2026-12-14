// guest_dxinterop.h - render the exported frame into a D3D11 texture shared with the host.
//
// The probe (tools/probe_interop.cpp) proved on this machine that WGL_NV_DX_interop2 works and
// that the FBO only attaches once the interop object is locked. This file does exactly that:
//   D3D11 device -> shared texture (NTHANDLE | KEYEDMUTEX) -> share handle -> GL texture -> FBO
// The handle is published through the bridge header so the host can OpenSharedResource1 it and
// sample it directly, which removes the per-frame glReadPixels + memory copy entirely.
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_1.h>
#include <GL/gl.h>

// ---- NV_DX_interop entry points -------------------------------------------
typedef HANDLE(WINAPI* CjPfnOpenDevice)(void*);
typedef BOOL(WINAPI* CjPfnCloseDevice)(HANDLE);
typedef HANDLE(WINAPI* CjPfnRegisterObject)(HANDLE, void*, GLuint, GLenum, GLenum);
typedef BOOL(WINAPI* CjPfnUnregisterObject)(HANDLE, HANDLE);
typedef BOOL(WINAPI* CjPfnSetShareHandle)(void*, HANDLE);
typedef BOOL(WINAPI* CjPfnLockObjects)(HANDLE, GLint, HANDLE*);
typedef BOOL(WINAPI* CjPfnUnlockObjects)(HANDLE, GLint, HANDLE*);

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER           0x8D40
#define GL_COLOR_ATTACHMENT0     0x8CE0
#define GL_FRAMEBUFFER_COMPLETE  0x8CD5
#endif
#define CJ_WGL_ACCESS_WRITE_DISCARD 0x0000

struct CjSharedTex
{
    bool               ready = false;
    ID3D11Device*      dev = nullptr;
    ID3D11Texture2D*   tex = nullptr;
    HANDLE             bridgeHandle = nullptr;   // NT handle published to the host
    HANDLE             glDevice = nullptr;
    HANDLE             glObject = nullptr;
    GLuint             glName = 0;
    GLuint             fbo = 0;
    int                w = 0, h = 0;
};

// Returns true when the guest can render into a host-visible texture.
// gldc is the HDC of the (hidden) window with the current GL context.
static CjSharedTex g_cjtex;

static bool CjbInitSharedTexture( HDC gldc, int w, int h )
{
    if( g_cjtex.ready ) return true;

    // 1) device
    D3D_FEATURE_LEVEL fl{}, want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    if( FAILED( D3D11CreateDevice( nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, want, 2,
                                   D3D11_SDK_VERSION, &g_cjtex.dev, &fl, nullptr ) ) )
        return false;

    // 2) shared texture: the format must match the GL internal format (RGBA8 <-> R8G8B8A8)
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    if( FAILED( g_cjtex.dev->CreateTexture2D( &td, nullptr, &g_cjtex.tex ) ) )
        return false;

    IDXGIResource1* res = nullptr;
    if( FAILED( g_cjtex.tex->QueryInterface( __uuidof( IDXGIResource1 ), (void**)&res ) ) || !res )
        return false;
    const HRESULT hr = res->CreateSharedHandle( nullptr, GENERIC_ALL, nullptr, &g_cjtex.bridgeHandle );
    res->Release();
    if( FAILED( hr ) || !g_cjtex.bridgeHandle )
        return false;

    // 3) hand it to GL
    auto pOpen = (CjPfnOpenDevice)wglGetProcAddress( "wglDXOpenDeviceNV" );
    auto pRegister = (CjPfnRegisterObject)wglGetProcAddress( "wglDXRegisterObjectNV" );
    auto pSetShare = (CjPfnSetShareHandle)wglGetProcAddress( "wglDXSetResourceShareHandleNV" );
    if( !pOpen || !pRegister )
        return false;

    g_cjtex.glDevice = pOpen( g_cjtex.dev );
    if( !g_cjtex.glDevice )
        return false;

    glGenTextures( 1, &g_cjtex.glName );
    glBindTexture( GL_TEXTURE_2D, g_cjtex.glName );
    if( pSetShare ) pSetShare( g_cjtex.tex, g_cjtex.bridgeHandle );
    g_cjtex.glObject = pRegister( g_cjtex.glDevice, g_cjtex.tex, g_cjtex.glName,
                                  GL_TEXTURE_2D, CJ_WGL_ACCESS_WRITE_DISCARD );
    if( !g_cjtex.glObject )
        return false;

    // 4) FBO - only attaches while the object is locked (see the probe result)
    auto pLock = (CjPfnLockObjects)wglGetProcAddress( "wglDXLockObjectsNV" );
    auto pUnlock = (CjPfnUnlockObjects)wglGetProcAddress( "wglDXUnlockObjectsNV" );
    auto pGenFbo = (void (APIENTRY*)(GLsizei, GLuint*))wglGetProcAddress( "glGenFramebuffers" );
    auto pBindFbo = (void (APIENTRY*)(GLenum, GLuint))wglGetProcAddress( "glBindFramebuffer" );
    auto pFboTex = (void (APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint))wglGetProcAddress( "glFramebufferTexture2D" );
    auto pFboStat = (GLenum (APIENTRY*)(GLenum))wglGetProcAddress( "glCheckFramebufferStatus" );
    if( !pLock || !pUnlock || !pGenFbo || !pBindFbo || !pFboTex || !pFboStat )
        return false;

    pLock( g_cjtex.glDevice, 1, &g_cjtex.glObject );
    pGenFbo( 1, &g_cjtex.fbo );
    pBindFbo( GL_FRAMEBUFFER, g_cjtex.fbo );
    pFboTex( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_cjtex.glName, 0 );
    const GLenum st = pFboStat( GL_FRAMEBUFFER );
    pUnlock( g_cjtex.glDevice, 1, &g_cjtex.glObject );
    pBindFbo( GL_FRAMEBUFFER, 0 );

    g_cjtex.w = w;
    g_cjtex.h = h;
    g_cjtex.ready = (st == GL_FRAMEBUFFER_COMPLETE);
    (void)gldc;
    return g_cjtex.ready;
}
