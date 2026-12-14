// viewmodel_inject.h - direct port of AhShitRim's model pipeline (skse/src/body/ModelView.cpp).
//
// The reference does four things, and all four are needed - keeping the template's material was
// the piece I had skipped:
//   1. LoadTemplate()  BSModelDB::Demand("Meshes\\Furniture\\Cart\\CartFurnStatic01.nif"),
//                      first BSTriShape whose rtti is "BSTriShape" and which has no skinInstance.
//   2. MakeTexture()   build mips, CreateTexture2D, wrap in BSGraphics::Texture + NiSourceTexture
//                      (the game only does that while loading a file, so it is hand-built).
//   3. MakeShader()    BSLightingShaderMaterialBase::CreateMaterial<BSLightingShaderMaterial>(),
//                      BSLightingShaderProperty::Create(), SetMaterial, flags.
//   4. MakeShape()     clone the template, repoint rendererData at our buffers, set counts, bound,
//                      shaderProperty, then attach.
#pragma once

#include <d3d11.h>
#include <RE/Skyrim.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

static void Log(const char* fmt, ...);   // plugin.cpp

static constexpr const char* kCjTemplateModel = "Meshes\\Furniture\\Cart\\CartFurnStatic01.nif";
static constexpr std::uint32_t kCjStride = 28;
static constexpr std::uint32_t kCjUvOffset = 16;
static constexpr std::uint32_t kCjNormalOffset = 20;
static constexpr std::uint32_t kCjTangentOffset = 24;

// The engine's own record is larger than the four fields we set; allocating only 0x20 let the
// renderer write past the end of our block, which is the crash that followed the attach.
struct CjRendererShape
{
    uint64_t vertexDesc;      // 0x00
    void*    vertexBuffer;    // 0x08
    void*    indexBuffer;     // 0x10
    uint32_t refCount;        // 0x18
    uint32_t pad0;            // 0x1C
    void*    rawVertexData;   // 0x20
    void*    rawIndexData;    // 0x28
    uint8_t  reserved[0x18];  // 0x30..0x47 headroom
};

static RE::NiPointer<RE::BSTriShape> g_viewmodelShape;
static RE::NiPointer<RE::NiNode>     g_viewmodelRoot;
static RE::NiPointer<RE::NiNode>     g_viewmodelTemplate;
static RE::NiSourceTexture*          g_viewmodelTexture = nullptr;
static CjRendererShape*              g_viewmodelData = nullptr;

static std::uint8_t CjByte(float a_unit)
{
    return static_cast<std::uint8_t>(std::clamp(std::lround((a_unit + 1.0f) * 127.5f), 0L, 255L));
}

static void CjTangentOf(const float n[3], float t[3])
{
    const bool useZ = std::abs(n[2]) < 0.9f;
    const float ax = useZ ? 0.0f : 1.0f;
    const float ay = useZ ? 0.0f : 0.0f;
    const float az = useZ ? 1.0f : 0.0f;
    float cx = ay * n[2] - az * n[1];
    float cy = az * n[0] - ax * n[2];
    float cz = ax * n[1] - ay * n[0];
    const float len = std::sqrt(cx * cx + cy * cy + cz * cz);
    if (len < 1e-6f) { t[0] = 1.0f; t[1] = 0.0f; t[2] = 0.0f; return; }
    t[0] = cx / len; t[1] = cy / len; t[2] = cz / len;
}

static void CjPackVertices28(const CjMesh& mesh, std::vector<std::uint8_t>& out)
{
    out.assign((size_t)mesh.verts.size() * kCjStride, 0);
    for (size_t i = 0; i < mesh.verts.size(); ++i) {
        const CjVertex& v = mesh.verts[i];
        std::uint8_t* p = out.data() + i * kCjStride;

        float t[3];
        CjTangentOf(v.nrm, t);
        const float b[3] = { v.nrm[1] * t[2] - v.nrm[2] * t[1],
                             v.nrm[2] * t[0] - v.nrm[0] * t[2],
                             v.nrm[0] * t[1] - v.nrm[1] * t[0] };

        const float position[4] = { v.pos[0], v.pos[1], v.pos[2], b[0] };
        std::memcpy(p, position, sizeof(position));

        const std::uint16_t uv[2] = { CjFloatToHalf(v.uv[0]), CjFloatToHalf(v.uv[1]) };
        std::memcpy(p + kCjUvOffset, uv, sizeof(uv));

        const std::uint8_t normal[4] = { CjByte(v.nrm[0]), CjByte(v.nrm[1]), CjByte(v.nrm[2]), CjByte(b[1]) };
        std::memcpy(p + kCjNormalOffset, normal, sizeof(normal));

        const std::uint8_t tangent[4] = { CjByte(t[0]), CjByte(t[1]), CjByte(t[2]), CjByte(b[2]) };
        std::memcpy(p + kCjTangentOffset, tangent, sizeof(tangent));
    }
}

static RE::BSGraphics::VertexDesc CjVertexDesc()
{
    using V = RE::BSGraphics::Vertex;
    const std::uint64_t flags = V::VF_VERTEX | V::VF_UV | V::VF_NORMAL | V::VF_TANGENT | V::VF_FULLPREC;
    const std::uint64_t raw = (kCjStride / 4) | (flags << 44);
    RE::BSGraphics::VertexDesc desc;
    std::memcpy(&desc, &raw, sizeof(raw));
    desc.SetAttributeOffset(V::VA_TEXCOORD0, kCjUvOffset);
    desc.SetAttributeOffset(V::VA_NORMAL, kCjNormalOffset);
    desc.SetAttributeOffset(V::VA_BINORMAL, kCjTangentOffset);
    return desc;
}

// ---- step 2: hand-built texture object (ModelView.cpp Wrap + Mips + MakeTexture)
static std::vector<std::vector<std::uint8_t>> CjMips(std::uint32_t w0, std::uint32_t h0, const std::uint8_t* rgba)
{
    std::vector<std::vector<std::uint8_t>> levels;
    levels.emplace_back(rgba, rgba + (size_t)w0 * h0 * 4);
    std::uint32_t w = w0, h = h0;
    while (w > 1 || h > 1) {
        const std::uint32_t nw = (std::max)(1u, w / 2), nh = (std::max)(1u, h / 2);
        const auto& src = levels.back();
        std::vector<std::uint8_t> dst((size_t)nw * nh * 4);
        for (std::uint32_t y = 0; y < nh; y++) {
            for (std::uint32_t x = 0; x < nw; x++) {
                const std::uint32_t x0 = x * 2, x1 = (std::min)(x0 + 1, w - 1);
                const std::uint32_t y0 = y * 2, y1 = (std::min)(y0 + 1, h - 1);
                for (std::uint32_t c = 0; c < 4; c++) {
                    const std::uint32_t sum = src[(y0 * w + x0) * 4 + c] + src[(y0 * w + x1) * 4 + c] +
                                              src[(y1 * w + x0) * 4 + c] + src[(y1 * w + x1) * 4 + c];
                    dst[(y * nw + x) * 4 + c] = (std::uint8_t)((sum + 2) / 4);
                }
            }
        }
        levels.push_back(std::move(dst));
        w = nw;
        h = nh;
    }
    return levels;
}

static RE::NiSourceTexture* CjMakeTexture(std::uint32_t width, std::uint32_t height, const std::uint8_t* rgba, const char* name)
{
    auto* device = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
    if (!device || !rgba || !width || !height)
        return nullptr;

    const auto levels = CjMips(width, height, rgba);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = (UINT)levels.size();
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = { 1, 0 };
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    std::vector<D3D11_SUBRESOURCE_DATA> init;
    std::uint32_t w = width;
    for (const auto& level : levels) {
        init.push_back({ level.data(), w * 4, 0 });
        w = (std::max)(1u, w / 2);
    }

    ID3D11Texture2D* texture = nullptr;
    if (FAILED(device->CreateTexture2D(&desc, init.data(), &texture)) || !texture) {
        Log("viewmodel: CreateTexture2D %ux%u failed", width, height);
        return nullptr;
    }

    ID3D11ShaderResourceView* view = nullptr;
    if (FAILED(device->CreateShaderResourceView(texture, nullptr, &view)) || !view) {
        Log("viewmodel: CreateShaderResourceView failed");
        texture->Release();
        return nullptr;
    }

    auto* renderer = (RE::BSGraphics::Texture*)RE::malloc(sizeof(RE::BSGraphics::Texture));
    std::memset(renderer, 0, sizeof(*renderer));
    renderer->texture = (REX::W32::ID3D11Texture2D*)texture;
    renderer->resourceView = (REX::W32::ID3D11ShaderResourceView*)view;
    renderer->width = (std::uint16_t)width;
    renderer->height = (std::uint16_t)height;
    renderer->mips = (std::uint8_t)levels.size();
    renderer->refCount = 1;

    static REL::Relocation<std::uintptr_t> vtable{ RE::NiSourceTexture::VTABLE[0] };
    auto* source = (RE::NiSourceTexture*)RE::malloc(sizeof(RE::NiSourceTexture));
    std::memset(source, 0, sizeof(*source));
    *reinterpret_cast<std::uintptr_t*>(source) = vtable.address();
    source->name = name;
    source->rendererTexture = renderer;
    return source;
}

// ---- step 3: shader (ModelView.cpp MakeShader)
static RE::BSLightingShaderProperty* CjMakeShader(RE::NiSourceTexture* diffuse, float alpha, bool twoSided)
{
    auto& shaderState = *RE::BSGraphics::State::GetSingleton();
    auto* material = RE::BSLightingShaderMaterialBase::CreateMaterial<RE::BSLightingShaderMaterial>();
    material->diffuseTexture = RE::NiPointer<RE::NiSourceTexture>(diffuse ? diffuse : shaderState.GetRuntimeData().defaultTextureWhite.get());
    material->normalTexture = shaderState.GetRuntimeData().defaultTextureNormalMap;

    auto* shader = RE::BSLightingShaderProperty::Create();
    shader->SetMaterial(material, true);   // material left alive on purpose: destroying it crashed the reference

    auto* own = static_cast<RE::BSLightingShaderMaterialBase*>(shader->material);
    own->diffuseTexture = material->diffuseTexture;
    own->normalTexture = material->normalTexture;
    own->materialAlpha = alpha;
    own->specularColorScale = 0.0f;

    using F = RE::BSShaderProperty::EShaderPropertyFlag;
    shader->flags.set(F::kReceiveShadows);
    shader->flags.set(F::kZBufferTest);
    shader->flags.set(F::kZBufferWrite);
    if (twoSided)
        shader->flags.set(F::kTwoSided);
    else
        shader->flags.reset(F::kTwoSided);
    return shader;
}

// ---- step 1: template
static RE::BSTriShape* CjLoadTemplate()
{
    if (!g_viewmodelTemplate) {
        if (RE::BSModelDB::Demand(kCjTemplateModel, g_viewmodelTemplate, {}) != RE::BSResource::ErrorCode::kNone || !g_viewmodelTemplate) {
            Log("viewmodel: template %s did not load", kCjTemplateModel);
            return nullptr;
        }
    }

    RE::BSTriShape* found = nullptr;
    RE::BSVisit::TraverseScenegraphGeometries(g_viewmodelTemplate.get(), [&](RE::BSGeometry* g) {
        const auto* rtti = g->GetRTTI();
        if (rtti && std::string_view(rtti->GetName()) == "BSTriShape" && !g->GetGeometryRuntimeData().skinInstance) {
            found = g->AsTriShape();
            return RE::BSVisit::BSVisitControl::kStop;
        }
        return RE::BSVisit::BSVisitControl::kContinue;
    });
    if (!found)
        Log("viewmodel: no plain BSTriShape in %s", kCjTemplateModel);
    return found;
}

// ---- step 4: shape
static RE::BSTriShape* CjBuildViewmodel(const CjMesh& mesh, RE::NiSourceTexture* diffuse, const char* tag)
{
    if (!mesh.loaded)
        return nullptr;

    ID3D11Device* device = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
    if (!device) { Log("%s: no D3D device", tag); return nullptr; }

    RE::BSTriShape* tmpl = CjLoadTemplate();
    if (!tmpl)
        return nullptr;

    std::vector<std::uint8_t> packed;
    CjPackVertices28(mesh, packed);

    std::vector<std::uint16_t> idx16(mesh.indices.size());
    for (size_t i = 0; i < mesh.indices.size(); ++i)
        idx16[i] = (std::uint16_t)mesh.indices[i];

    D3D11_BUFFER_DESC vdesc{};
    vdesc.ByteWidth = (UINT)packed.size();
    vdesc.Usage = D3D11_USAGE_DYNAMIC;
    vdesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vdesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_SUBRESOURCE_DATA vinit{ packed.data(), 0, 0 };

    D3D11_BUFFER_DESC idesc{};
    idesc.ByteWidth = (UINT)(idx16.size() * sizeof(std::uint16_t));
    idesc.Usage = D3D11_USAGE_IMMUTABLE;
    idesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA iinit{ idx16.data(), 0, 0 };

    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* ib = nullptr;
    if (FAILED(device->CreateBuffer(&vdesc, &vinit, &vb)) || FAILED(device->CreateBuffer(&idesc, &iinit, &ib))) {
        Log("%s: CreateBuffer failed", tag);
        if (vb) vb->Release();
        return nullptr;
    }

    // Allocated with the game's own allocator: the engine releases rendererData through its own
    // path, and a std::malloc block handed to it is what crashes (SkyCraft's note on
    // BSTriShape::CreateClone and the renderer add-ref explains why).
    auto* data = (CjRendererShape*)RE::malloc(sizeof(CjRendererShape));
    std::memset(data, 0, sizeof(*data));
    data->vertexBuffer = vb;
    data->indexBuffer = ib;
    data->refCount = 1;

    const auto desc = CjVertexDesc();
    std::memcpy(&data->vertexDesc, &desc, sizeof(data->vertexDesc));

    auto* shape = (RE::BSTriShape*)tmpl->Clone();
    if (!shape) {
        Log("%s: Clone failed", tag);
        RE::free(data);
        vb->Release();
        ib->Release();
        return nullptr;
    }

    shape->name = "CjViewmodel";

    auto& geometry = shape->GetGeometryRuntimeData();
    geometry.vertexDesc = desc;
    geometry.rendererData = reinterpret_cast<RE::BSGraphics::TriShape*>(data);
    geometry.skinInstance.reset();

    auto& counts = shape->GetTrishapeRuntimeData();
    counts.vertexCount = (std::uint16_t)mesh.verts.size();
    counts.triangleCount = (std::uint16_t)(mesh.indices.size() / 3);

    float maxR2 = 0.0f;
    for (const auto& v : mesh.verts) {
        const float r2 = v.pos[0] * v.pos[0] + v.pos[1] * v.pos[1] + v.pos[2] * v.pos[2];
        if (r2 > maxR2) maxR2 = r2;
    }
    auto& bound = shape->GetModelData().modelBound;
    bound.center = RE::NiPoint3(0.0f, 0.0f, 0.0f);
    bound.radius = std::sqrt(maxR2) * 1.5f + 1.0f;

    // The template's own material would draw a cart texture; the reference always builds its own.
    // In this SDK the property lives in GEOMETRY_RUNTIME_DATA, not MODEL_DATA.
    auto* shader = CjMakeShader(diffuse, 1.0f, false);
    if (shader)
        geometry.shaderProperty.reset(static_cast<RE::BSShaderProperty*>(shader));
    else
        Log("%s: shader creation failed, keeping the template material", tag);

    Log("%s: built %zu verts, %zu tris, stride %u, radius %.1f, shader %p",
        tag, mesh.verts.size(), mesh.indices.size() / 3, kCjStride, bound.radius, (void*)shader);

    g_viewmodelData = data;
    g_viewmodelShape.reset(shape);
    return shape;
}
