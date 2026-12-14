// skinsys.h - skeletal animation for the CS viewmodel, loaded from the CJAN file that
// mdl2anim.py writes.
//
// Layout (see the exporter):
//   'CJAN', u32 version, u32 numBones, u32 numSeqs
//   bones: int32 parent, float bindRot[3] (degrees), float bindPos[3]
//   seqs : char name[32], float fps, u32 numFrames, numFrames * numBones * 6 floats
//          channels 0..2 = rotation X/Y/Z degrees, 3..5 = position X/Y/Z
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static constexpr int kMaxBones = 64;

struct CjBone
{
    int   parent;
    float bindRot[3];
    float bindPos[3];
};

struct CjSeq
{
    std::string name;
    float       fps = 30.0f;
    uint32_t    frames = 0;
    std::vector<float> data;   // frames * bones * 6
};

struct CjSkin
{
    std::vector<CjBone> bones;
    std::vector<CjSeq>  seqs;
    bool                loaded = false;

    int FindSeq(const char* name) const
    {
        for (size_t i = 0; i < seqs.size(); ++i)
            if (seqs[i].name == name)
                return (int)i;
        return -1;
    }
};

static bool CjLoadSkin(const char* path, CjSkin& out)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f)
        return false;

    char magic[4]{};
    uint32_t ver = 0, nb = 0, ns = 0;
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "CJAN", 4) != 0) { fclose(f); return false; }
    if (fread(&ver, 4, 1, f) != 1 || fread(&nb, 4, 1, f) != 1 || fread(&ns, 4, 1, f) != 1) { fclose(f); return false; }
    if (nb == 0 || nb > kMaxBones || ns > 64) { fclose(f); return false; }

    out.bones.resize(nb);
    for (uint32_t i = 0; i < nb; ++i) {
        int32_t parent = 0;
        float   rot[3]{}, pos[3]{};
        if (fread(&parent, 4, 1, f) != 1) { fclose(f); return false; }
        if (fread(rot, 4, 3, f) != 3 || fread(pos, 4, 3, f) != 3) { fclose(f); return false; }
        out.bones[i].parent = parent;
        memcpy(out.bones[i].bindRot, rot, sizeof(rot));
        memcpy(out.bones[i].bindPos, pos, sizeof(pos));
    }

    out.seqs.resize(ns);
    for (uint32_t s = 0; s < ns; ++s) {
        char name[32]{};
        float fps = 30.0f;
        uint32_t nf = 0;
        if (fread(name, 1, 32, f) != 32) { fclose(f); return false; }
        if (fread(&fps, 4, 1, f) != 1 || fread(&nf, 4, 1, f) != 1) { fclose(f); return false; }
        name[31] = 0;
        out.seqs[s].name = name;
        out.seqs[s].fps = fps > 0.0f ? fps : 30.0f;
        out.seqs[s].frames = nf;
        out.seqs[s].data.resize((size_t)nf * nb * 6);
        if (nf && fread(out.seqs[s].data.data(), 4, out.seqs[s].data.size(), f) != out.seqs[s].data.size()) {
            fclose(f);
            return false;
        }
    }
    fclose(f);
    out.loaded = true;
    return true;
}

// ---- small matrix helpers (row-major 4x4, translation in the last row)
static void CjMatIdentity(float m[16])
{
    memset(m, 0, sizeof(float) * 16);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void CjMatMul(const float a[16], const float b[16], float out[16])
{
    float t[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = s;
        }
    memcpy(out, t, sizeof(t));
}

// Z * Y * X rotation with a translation, angles in degrees (GoldSrc convention)
static void CjMatFromEuler(const float rotDeg[3], const float pos[3], float out[16])
{
    const float rx = rotDeg[0] * 3.14159265f / 180.0f;
    const float ry = rotDeg[1] * 3.14159265f / 180.0f;
    const float rz = rotDeg[2] * 3.14159265f / 180.0f;
    const float cx = cosf(rx), sx = sinf(rx);
    const float cy = cosf(ry), sy = sinf(ry);
    const float cz = cosf(rz), sz = sinf(rz);

    out[0] = cz * cy;
    out[1] = sz * cy;
    out[2] = -sy;
    out[3] = 0.0f;

    out[4] = cz * sy * sx - sz * cx;
    out[5] = sz * sy * sx + cz * cx;
    out[6] = cy * sx;
    out[7] = 0.0f;

    out[8] = cz * sy * cx + sz * sx;
    out[9] = sz * sy * cx - cz * sx;
    out[10] = cy * cx;
    out[11] = 0.0f;

    out[12] = pos[0];
    out[13] = pos[1];
    out[14] = pos[2];
    out[15] = 1.0f;
}

static void CjMatRigidInverse(const float m[16], float out[16])
{
    // rotation transpose + rotated translation
    out[0] = m[0]; out[1] = m[4]; out[2] = m[8];  out[3] = 0.0f;
    out[4] = m[1]; out[5] = m[5]; out[6] = m[9];  out[7] = 0.0f;
    out[8] = m[2]; out[9] = m[6]; out[10] = m[10]; out[11] = 0.0f;
    const float tx = m[12], ty = m[13], tz = m[14];
    out[12] = -(tx * out[0] + ty * out[4] + tz * out[8]);
    out[13] = -(tx * out[1] + ty * out[5] + tz * out[9]);
    out[14] = -(tx * out[2] + ty * out[6] + tz * out[10]);
    out[15] = 1.0f;
}

// Bind pose world matrices per bone, plus their inverses.
static void CjBuildBind(const CjSkin& skin, std::vector<float>& outWorld, std::vector<float>& outInv)
{
    const int n = (int)skin.bones.size();
    outWorld.assign((size_t)n * 16, 0.0f);
    outInv.assign((size_t)n * 16, 0.0f);
    for (int i = 0; i < n; ++i) {
        float local[16];
        CjMatFromEuler(skin.bones[i].bindRot, skin.bones[i].bindPos, local);
        const int p = skin.bones[i].parent;
        if (p >= 0 && p < n)
            CjMatMul(local, outWorld.data() + (size_t)p * 16, outWorld.data() + (size_t)i * 16);
        else
            memcpy(outWorld.data() + (size_t)i * 16, local, sizeof(local));
        CjMatRigidInverse(outWorld.data() + (size_t)i * 16, outInv.data() + (size_t)i * 16);
    }
}

// Skin matrices for one frame of a sequence: world(anim) * inverse(world(bind)).
static void CjBuildFrame(const CjSkin& skin, const CjSeq& seq, float timeSec,
                         const std::vector<float>& bindInv, float outMats[16 * kMaxBones])
{
    const int n = (int)skin.bones.size();
    if (seq.frames == 0 || n == 0)
        return;

    const float f = timeSec * seq.fps;
    const uint32_t f0 = (uint32_t)f % seq.frames;
    const uint32_t f1 = (f0 + 1) % seq.frames;
    const float   t = f - floorf(f);

    std::vector<float> world((size_t)n * 16, 0.0f);
    for (int i = 0; i < n; ++i) {
        const float* a = seq.data.data() + ((size_t)f0 * n + i) * 6;
        const float* b = seq.data.data() + ((size_t)f1 * n + i) * 6;
        float rot[3], pos[3];
        for (int c = 0; c < 3; ++c) {
            rot[c] = a[c] + (b[c] - a[c]) * t;
            pos[c] = a[3 + c] + (b[3 + c] - a[3 + c]) * t;
        }
        float local[16];
        CjMatFromEuler(rot, pos, local);
        const int p = skin.bones[i].parent;
        if (p >= 0 && p < n)
            CjMatMul(local, world.data() + (size_t)p * 16, world.data() + (size_t)i * 16);
        else
            memcpy(world.data() + (size_t)i * 16, local, sizeof(local));

        CjMatMul(world.data() + (size_t)i * 16, bindInv.data() + (size_t)i * 16, outMats + (size_t)i * 16);
    }
}
