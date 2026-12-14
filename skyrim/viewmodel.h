// viewmodel.h - loads the converted CS viewmodel mesh and (in a second step) injects it into the
// first-person node. Header-only so the plugin stays a single translation unit.
//
// Mesh file: Data/SKSE/Plugins/CjBridge/v_ak47.bin
//   magic 'CMDL', u32 version, u32 numVerts, u32 numIndices,
//   verts (float3 pos, float3 normal, float2 uv), indices (u32)
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>

struct CjVertex
{
    float pos[3];
    float nrm[3];
    float uv[2];
};

struct CjMesh
{
    std::vector<CjVertex>  verts;
    std::vector<uint32_t>  indices;
    std::vector<uint8_t>   bones;   // per-vertex bone index, trailing block in the .bin
    bool loaded = false;
};

// The 24-byte vertex layout Skyrim uses for static shapes: half4 position, half2 uv,
// ubyte4 normal, ubyte4 binormal, ubyte4 colour.
// stride lives in viewmodel_inject.h (28 bytes, as the reference packs it)

static uint16_t CjFloatToHalf(float f)
{
    uint32_t x;
    memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000;
    int32_t  exp  = (int32_t)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFF;
    if (exp <= 0)
        return (uint16_t)sign;
    if (exp >= 31)
        return (uint16_t)(sign | 0x7C00);
    return (uint16_t)(sign | (exp << 10) | (mant >> 13));
}

static uint8_t CjPackSnorm(float v)
{
    if (v < -1.0f) v = -1.0f;
    if (v > 1.0f) v = 1.0f;
    return (uint8_t)(int8_t)lroundf(v * 127.0f);
}

static bool CjLoadMesh(const char* path, CjMesh& out)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f)
        return false;

    char magic[4]{};
    uint32_t version = 0, nv = 0, ni = 0;
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "CMDL", 4) != 0) { fclose(f); return false; }
    if (fread(&version, 4, 1, f) != 1 || fread(&nv, 4, 1, f) != 1 || fread(&ni, 4, 1, f) != 1) { fclose(f); return false; }
    if (nv == 0 || nv > 200000 || ni == 0 || ni > 600000) { fclose(f); return false; }

    out.verts.resize(nv);
    out.indices.resize(ni);
    if (fread(out.verts.data(), sizeof(CjVertex), nv, f) != nv) { fclose(f); return false; }
    if (fread(out.indices.data(), sizeof(uint32_t), ni, f) != ni) { fclose(f); return false; }

    out.bones.assign(nv, 0);
    if (fread(out.bones.data(), 1, nv, f) != nv)
        out.bones.assign(nv, 0);   // older file without the bone block: everything on bone 0

    fclose(f);

    out.loaded = true;
    return true;
}

// 24-bit BMP -> RGBA, enough for the textures the MDL converter writes.
static bool CjLoadBMP(const char* path, std::vector<std::uint8_t>& rgba, int& outW, int& outH)
{
    FILE* fp = nullptr;
    if (fopen_s(&fp, path, "rb") != 0 || !fp)
        return false;

    unsigned char header[54]{};
    if (fread(header, 1, 54, fp) != 54 || header[0] != 'B' || header[1] != 'M') { fclose(fp); return false; }

    const int w = *(int*)(header + 18);
    const int h = *(int*)(header + 22);
    const int bpp = *(short*)(header + 28);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || bpp != 24) { fclose(fp); return false; }

    const int stride = (w * 3 + 3) & ~3;
    std::vector<std::uint8_t> row(stride);
    rgba.assign((size_t)w * h * 4, 255);

    for (int y = h - 1; y >= 0; --y) {
        if (fread(row.data(), 1, stride, fp) != (size_t)stride) break;
        for (int x = 0; x < w; ++x) {
            std::uint8_t* p = rgba.data() + ((size_t)y * w + x) * 4;
            p[0] = row[x * 3 + 2];
            p[1] = row[x * 3 + 1];
            p[2] = row[x * 3 + 0];
            p[3] = 255;
        }
    }
    fclose(fp);
    outW = w;
    outH = h;
    return true;
}